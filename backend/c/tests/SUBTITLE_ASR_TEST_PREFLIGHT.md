# ASR diagnostic test preflight (partial only)

Source-first: original `rust/src/subtitle_asr_test_v1.rs` handlers consume
complete serde JSON Value with last duplicate semantics. `valid_input`
checks scalar length/type/required before trim; numeric/bool allow null,
with external validation ordered base URL, key, model, six numeric fields,
then two bools. Groq checks key/model then trims and checks allowed model;
Cloudflare checks account/model/key, then ASCII account and @cf model.
These latter semantic failures are caught inside the diagnostic outcome:
HTTP 200 with ok:false, null status_code, empty text, 0 segments, measured
elapsed_ms and static original error. A whitespace-only account passes the
original ASCII predicate; it must not produce a fabricated invalid-account
receipt. Rust has no writes gate on these diagnostics.

After these points Rust resolves URL/config/key, generates WAV or uses
FFmpeg for Groq FLAC, requests actual provider, parses response and builds
success/failure DTO. C does NONE of these operations. External semantic URL
validation intentionally held; so are every other request that might reach
provider settings/credentials/transport. The frontend caller
`src/web/src/pages/SettingsASRPage.tsx` distinguishes HTTP errors and
ok:false diagnostic outcomes. Original tests `cloudflare_asr_isolated.py`
and source unit tests use numeric-loopback transport/segment oracle; no C
transport added here.

The exact existing three route handlers now dispatch a bounded detached
pure function after existing browser or internal HMAC auth and JSON MIME.
The shared 2MiB request cap, slot limit, body ownership/cancellation and
error transport are retained. The parser uses an owned padded in-situ
copy cleared at teardown; supplied api_key is inspected only for type
and length, never echoed, logged, decrypted or resolved. No access to
DB, environment settings, file, subprocess, URL resolution or network.

Whole Value depth is bounded, malformed/raw NUL returns status400 plain
parse error (dynamic serde location/detail not claimed exact), and
near-overflow finite doubles and shapes >524288 values hold501.
Non-integer numbers near external min/max bounds hold501 conservatively
rather than claim float-rounding/error-order equivalence; exact integer
boundaries and clearly invalid numbers remain qualified. No fake success,
no provider calls, no change to raw-path ingress/auth/wildcard rules.
All three routes remain inventory_only and are marked partial only (not
implemented or contract_verified) after actual differential and source review.

Run actual dual browser/HMAC fixture:

```sh
python3 -B -u backend/c/tests/subtitle_asr_test_preflight_differential.py
```

Disposable PG18 synthetic instance, original Rust and C binaries, numeric
loopback trap and explicit test-only override for original Groq/Cloudflare.
Only original pre-DB validation/failure cases are invoked on Rust; all
valid/uncertain enabled cases are C-only501. Test 400 errors and order,
200 failure receipt ignoring dynamic elapsed, complete JSON depth/malformed,
auth/MIME, Unicode scalar/trim/NUL, no synthetic key disclosure and DB
fingerprint/trap unchanged. No actual model, audio, external networking or
production access.
