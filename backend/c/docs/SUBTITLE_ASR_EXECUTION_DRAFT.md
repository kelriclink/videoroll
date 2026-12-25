# B104 ASR diagnostic wire execution (source-only draft)

Explicit dependency on immutable B96 a014d39e410a164814bae3c9bf370f8f2a4317a9
and B92 shared diagnostic transport. No route activation, build, test,
database/account/credential/provider/media operation or inventory promotion.
Both VR_WITH_UNQUALIFIED_ASR_DIAGNOSTICS and
VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS must be explicitly numeric 1;
no repository target enables them. Source normal builds return held
before media generation, credential access, DNS or HTTP.

## Source mapping

Rust rust/src/subtitle_asr_test_v1.rs: valid_input/valid_numeric/valid_bool
and the exact three handler sequences. Existing preflight remains same;
new qualify output distinguishes an ordinary validated request from
conservative 501 holds. Input JSON is decoded in owned scrubbed insitu
storage. Future trusted caller must supply independently qualified
original subtitle.asr raw setting snapshot, projected settings view
(subtitle_asr_settings_v1::view), env key fallback and test override
presence. No DB loader or auth/ingress changes here.

- Original external URL path shaping /v1/audio/transcriptions, replacing
  /chat/completions suffix, same default model whisper-1, explicit trimmed
  request key wins; stored decode and env fallback next. External stored
  key cannot be sent to different or unqualified configured endpoint
  (intentional security hold beyond Rust). Exact fixed one-second mono
  PCM16 16k WAV header/32000 zero PCM bytes created in memory only.
  Multipart includes verbose_json, temperature=0, file name/MIME,
  beam_size=5/word_timestamps/etc. Original request nonnull option
  overrides projected settings then fallback. Max segment settings are
  validated by source preflight but not sent by Rust. Only first
  external HTTP400 or422 triggers one minimal form, new identical WAV,
  model and verbose_json/file, no temperature or external fields.
- Groq validates exact whisper-large-v3 or turbo, key required, fixed
  official URL, FLAC multipart name/MIME and no external options/retry.
  Source uses native official libavcodec FLAC and libavformat custom
  bounded memory IO with fixed 16000 zero samples, mono, 16k, s16, one
  thread, 20s bounded loop/cancellation. No file, arbitrary executable,
  device or external media. Rust invokes ffmpeg subprocess; semantic PCM
  equivalence (not FLAC bytes equality) must be tested. Official FFmpeg
  dev headers present on Link; no install/build. Experimental target
  linkage needs separately reviewed libavcodec/libavformat/libavutil
  configuration; normal guarded source does not require those headers.
- Cloudflare validates source account/model before key, fixed official
  https://api.cloudflare.com/client/v4/accounts/{account}/ai/run/{model},
  no test override or arbitrary destination. Conservative hold empty,
  dot/dotdot or ambiguous path segments. Actual JSON {"audio":base64 fixed
  WAV,"task":"transcribe"}, no retry.
- Share B92/B85 destination parse, bounded all-address DNS/public checks,
  exact opensocket pinning, TLS host/peer verification, redirects/proxy
  disabled, 30s each attempt, fixed JSON or fixed multipart Content-Type
  and checked collision-free synthetic boundary, bounded 2MiB receive.
  Raw wire preserves exact octets for existing subtitle_asr_success
  lexical numeric/segment/words/text DTO; no JSON canonicalization here.
  Old catalog GET and JSON diagnostic path unchanged in intended
  behavior. Owned raw response memory scrubbed on clear. No ASR model
  usage ledger writes (Rust diagnostic doesn't do so).
- Actual transport HTTP failures, malformed JSON, nonobject Whisper,
  Cloudflare success=false and successful segment envelopes classified.
  Original success DTO status_code null and elapsed, plus longest
  segment fields only external. Safe failure DTO uses source status and
  prefixes; raw Whisper remote body or Cloudflare error content withheld
  (no provider-controlled secret echo). Transport URL/error detail
  sanitized; exact raw error string parity is explicitly held. An
  unqualified response parser or security hold never fabricates success.

## Holds before activation

Exact raw ingress/auth, credential-safe bounded DB/settings-view and env
snapshot acquisition (original reads URL/model validation before settings
where applicable), loopback test base and real provider settings not yet
qualified. No local/private address or arbitrary plaintext, query/fragment
and authority percent aliases held; B92 public HTTPS subset deliberately
stricter than original reqwest. Fixed boundary collision holds; exact
multipart normal wire field order/encoding/JSON numeric/option coercion,
FFmpeg PCM/FLAC decode equivalence, real cancellation/deadline and bounded
response (Rust had unbounded .json/.text), failure-body sanitization and
raw success parser extreme numeric/duplicate/empty input holds need actual
isolated synthetic tests. Verify B85 GET/B92 JSON and B96 vector regression.
No real account/provider/model/media, no external communication, no API
status or full contract promotion.
