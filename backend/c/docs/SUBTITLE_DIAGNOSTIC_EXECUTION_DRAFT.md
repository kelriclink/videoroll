# B92 subtitle provider diagnostics (source-only draft)

Base: 453ff18dd156d9f187de0ba4cb5c08a533473597. **No build, test,
live call, model invocation, DB access/write, production or API inventory
promotion.** Both existing HTTP handlers continue preflight-only (501 for
valid requests). The new worker snapshot execution entrypoints default to a
hold before credential resolution, DNS, HTTP or ledger. The experimental
compile definition VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS is intentionally
not enabled by any repository build target or runtime environment option.
It is not an approved activation mechanism.

## Rust source mapping

- rust/src/subtitle_translate_test_v1.rs: typed default request and trim/count/
  style, original settings/profile selection, providers::resolve or
  media::index_translate::options/url, exact prompt and existing model option
  projection, single request (no retry even if model max_retries configured),
  5..300s timeout, 256KiB receipt, message text and translated_text DTO.
  Existing translate_test.c parses/prepares/validates this shape. New
  vr_translate_test_execute_snapshot connects that normal request to the
  shared HTTPS POST adapter with one real attempt and records it via
  vr_model_usage_record **before** content/translation JSON validation. The
  DB lane is not held across outbound waits; best-effort usage insert is
  never retried and cannot invalidate a successful content outcome.
  Rust ai_usage::chat_json_inner (transport, non-2xx, declared/chunk
  oversize, read, JSON, success and context/thinking rejection) informs
  transport receipt classification; existing model decoder handles JSON/SSE.
- rust/src/subtitle_remaining_v1.rs: embedding_test typed object/positional
  extraction, default text, trim and 2000-char cap. Existing preflight is
  refactored to share this parser with an owned typed DTO; preflight passes
  NULL, so it still does not copy API key strings. A future worker calls
  vr_embedding_test_parse and clears the DTO (key bytes scrubbed).
- rust/src/subtitle_embedding_infer_v1.rs: load_db reads original
  subtitle.translate row, original view defaults, stored provider/model/
  dimensions/device/dir, credential decode/environment fallback and base
  endpoint validation BEFORE request overrides. Input provider trim/lower,
  model trim/count, key, base URL, timeout, dimensions, dir/device precedence
  follows handler order. Remote OpenAI request uses model/input/dimensions,
  one HTTPS request per attempt; max 3 attempts with 250 then 500ms backoff
  for transport errors or HTTP429/5xx only. Non-2xx/JSON/body errors and
  vector f32 finite/range/dimension checks produce the intended errors and
  provider/model/dimensions/expected_dimensions/ok DTO. Remote zero vector
  is not rejected (Rust remote code accepts it). No AI usage ledger for
  embedding_test (original doesn't write it).
  Local OpenVINO device validation is implemented, but trusted model path
  resolution/adapter invocation/output remains held; no local fake success.

## Shared outbound transport and holds

B85 subtitle_remote_models.c retains existing GET catalog suffix and
catalog-only mock admission. The common exact URL parser is factored from
that function, with a separate flag that **cannot** admit the GET mock
for diagnostics. The POST core reuses B85 bounded all-address DNS resolver,
public-IP checks, CURLOPT_RESOLVE and opensocket pinning, no proxies or
redirects, TLS peer/host verification and bounded receive/cancel. It takes
only known JSON body, optional fixed Index User-Agent, bounded Bearer token
(no control/non-ASCII bytes), finite timeout and response budget. It scrubs
owned authorization header and raw response storage. No real secrets are
present in this patch. DNS/public destination policy failure happens before
an HTTP attempt; it remains a held local/destination case, not a synthetic
billable receipt. Real failed curl attempts are classified for telemetry.
Embedding stored/environment key is never transmitted to a different
request-overridden endpoint without an explicitly supplied request key.
This is a deliberate security hold beyond Rust's permissive override.

Before enabling any normal route, independently qualify:
- safe exact raw ingress, outer authorization and trusted worker ownership;
  credential-safe bounded DB snapshot acquisition of original settings,
  effective profile, exact selected catalog, stored secret envelope and
  configured environment fallback. Worker execution APIs accept these
  **already qualified** snapshots, do not load them or register routes.
  Rust's separate reads and precedence must be tested including concurrent
  changes; existing validation-only projection must not be bypassed.
- URL normalization/path/Unicode/loopback differences (the POST adapter
  accepts only B85 public HTTPS subset, no literal/DNS local endpoint), exact
  allowed provider destinations and stored/override origin binding,
  isolated synthetic provider with strict identity and realistic wire tests.
  No real account/provider, key, model or usage charge is authorized.
- HTTP status reason phrase coverage, DNS/admission hold vs Rust transport
  error, cancellation/unknown receipt outcome, JSON duplicate/extreme
  persisted values, malformed credential/URL and request-type precedence,
  bounded embedding response (2MiB safety cap; Rust remote response.json
  currently has no explicit such cap), fractional timeout rounding and
  real local model trust/adapter. Do not claim exact HTTP/DTO/error contract
  on held edge cases or invent provider success.
- B85 GET regression and actual transport/usage ledger/DB tests using
  disposable synthetic DB/provider only; source closure and independent
  review before build. Existing routes, inventory and production remain
  unchanged.
