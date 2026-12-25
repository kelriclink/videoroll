# B196 native generic Stage Gateway source-only

Rust `executor.rs::remote / execute / worker_loop_inner`: only Subtitle's
native-ASR-unavailable fallback, Dubbing's enabled/no-speech/configuration
fallback, and nonnative Publish after dynamic selection and source authorization.
Render, Download and Cleanup use other transports. `GatewayRequest` exactly
job_id/workflow_id/task_id/operation_key/payload, POST fixed
/v2/stages/{subtitle,dubbing,publish}, x-videoroll-v2-internal-token,
240s timeout. `GatewayResponse` status String, optional result Value,
ticket/detail optional String; known-field duplicates reject. 202 cannot
complete or skip, accepted (any success HTTP status) requires nonempty
ticket, scheduler length<=1024. Native-batch prefix held separately.
Publish completion requires confirmed true and first-present bvid/external_id
string of 6..200 UTF8 bytes. Full Rust scheduler settlement not inferred from
the wire reply; completed/skipped explicitly private held results, no success.

Source-only private opaque unminted owner binds exact DB pool, claimed WorkItem and
selected route/credential/endpoint via constant-false authority (cannot enable
via flag or caller). Owner-supplied canonical loopback HTTP or HTTPS DNS name,
known numeric peer+port, fixed bounded URL and header, no proxy/netrc/redirect,
CURL pin and exact open-socket peer plus final peer/port/effective URL/TLS
validation, no ambient credentials/cookies. An explicitly initialized atomic one-use owner CAS precedes snapshot or transport;
rejected concurrent starts preserve their output. One request attempt, bounded
2MiB request/response and 64KiB headers, 240s curl total. Original WorkItem
DTO read directly from DB with exact job/parent/lease; renew under current
generation and unchanged DTO plus subtitle lease sidecar where matching,
30s monotonic callback. Neither transaction nor caller-supplied raw payload
spans external operation. Unknown transport/side effects never retry; record
attempt before curl perform; complete wire response is private retained
(including invalid response), credential/temporary owned bytes wiped; actual
curl/JSON internal copies and DNS resolver/owner are still unqualified.

Only accepted ticket can be settled: exact parent->workflow->job locks,
lease/current generation/DTO recheck, awaiting with same ticket, lease
cleared, job.awaiting event and final exact proof before commit. Unknown commit
explicit state. Future routing and stage-specific completed/skipped ledger
settlement remain held; native publish policy authorization and subtitle/
dubbing fallback selection proof are owner requirements, no attempt to
infer them from the route name. No live auth/token/URL/DB/provider/process,
no route/API activation, build/test/push/status. Conservative canonical URL
subset, strict loopback and bounded DNS name, no redirects, IP SAN HTTPS held;
full serde JSON depth/numeric/duplicates and request projection/response
framing/timeout/heartbeat/cancel fidelity require independent actual tests.
Synchronous libpq callback not an absolute wall deadline; real credential
memory zeroization and endpoint ownership, peer qualification and external
reconciliation require independent qualification before removing hard gate.
