# Recommendation: carry forward bounded actual source from the pause checkpoint

Base 3ed86a8a. This is a selected source transplant (not a merge of the
diverged old integration branch). Reuses the prior private recommendation
work from 6ba9edf9, 8eb871c7, 8cf53989, af88615e, 30571e04, c67aa0cc,
fffaa42f and 9fa92b7b without the unrelated SAU/model/publish controllers.

## Compared behavior

- Original Rust `bilibili_account_v1.rs::{TypeRecommendRequest,
  recommend_archive_type,recommend_type_impl,type_options,type_choice,
  bili_get_from,bili_get_cookie,cookie_header,stored}`, and
  `providers.rs::{resolve,selected_model,read_catalog,decode_secret}`,
  `settings.rs::effective`, `ai_usage::chat_json`. Browser route is
  `browser_gateway_v1.rs` /api/v1/bilibili/archive/type/recommend.
- Stored Cookie required, current global OpenAI provider/model selected,
  task summary or supplied text, exact legacy Bili creator partition fetch
  and positive ID from the returned candidate list; fixed system/user
  prompt, JSON mode, model options, actual measured usage, soft failure
  only for a real observed terminal provider error. No invented category,
  provider result or fake usage. This ports the Rust existing legacy
  partition implementation, not a new Bilibili API version.
- Existing C model provider, type prepare/choose, usage, Bili auth/secret
  logic remain the common algorithms. Ordinary normalized LWS both API
  roles now perform real *pure* typed request preflight after existing
  auth/MIME; a valid request gets an honest 501 for held transport, never
  starts an owned provider operation. Original route inventory unchanged.

## Actual independent source composition

The private owner uses the prior byte-preserving raw H1 parser, exact
POST target, trusted v2 token, strict ordinary JSON framing and loopback
peer. It starts and owns a dedicated PostgreSQL session outside requests.
Two actual bounded Cookie projections and one repeatable-read fixed-ID
settings/profile/selected model/credential/summary read-only transaction
use nonblocking libpq with monotonic deadline, 3 s statement timeout,
ordered phase/identity checks, proven ROLLBACK ACK or physical connection
discard. Query text is compile-fixed, no arbitrary SQL, and only the
selected credential can cross the PostgreSQL result boundary. No
legacy Fernet key file under a bounded request.

Separate explicit fixed-core object variant retains actual libcurl
partition GET and actual model POST through previous strict public IPv4
pin, peer, TLS, no DNS fallback/proxy/redirect/retry and credential
separation/reflection checks. All six provision values (two exact pins,
model host/base/endpoint, model/provider identities) must be nonsecret,
reviewed and provided at configure time; there are no defaults. Normal
vr_services does not receive these definitions. Outer raw header budget
6 s, body budget 15 s; owned operation now has a single 150 s total
deadline (diagnostic-only 15 s) compatible with Rust short partition and
<=120 s model timeout. All individual operations consume that budget.
The one-use owner retires after any operation; peer monitor cancel/expiry
cannot mint a response. Actual measured successful/terminal model
metadata only is submitted best effort to the fixed typed queue. The
independent startup usage pool consumes at most one event after locally
written response; legacy pricing/insert may block outside the request
deadline, no synchronous usage in the request, no retry after unknown.

No transport, startup, real credential or provider was exercised during
this source wave. The fixed object and private listener remain
OFF-default and noninstalled. Exact llhttp version is required (not
confirmed available on Link). No API status promotion or ordinary LWS
mutation/egress gate lifted. Actual startup supervisor, independently
trusted current public pins, real provider authority, runtime CA policy,
full raw/typed diagnostics/effects and reference performance remain
unqualified; this is not production cutover.

## Deferred fixture source

- `vr_bili_recommend_owned_preflight` exercises typed body/preflight,
  projection of synthetic in-memory Cookie fields and normal hard-501
  provider stubs. No network/DB/provider.
- `vr_bili_recommend_owned_db_driver` and
  `tests/bili_recommend_owned_db.py --fixture-netns` exercise actual
  fixed-ID SQL in a guarded disposable socket-only PostgreSQL instance,
  selected-only credential projection, summary, order/mismatched parameter
  refusal, cancellation and unchanged DB fingerprint. Input via exact
  `VIDEOROLL_BILI_RECOMMEND_DB_FIXTURE` driver path. All values synthetic.
- Original B115 type core and model usage tests retained. Neither new
  fixture is claimed executed. Need independent static review, normal
  C build, isolated DB testing and separately configured exact H1 builds.
  Never run the fixed public-pin provider core as a routine fixture.

Independent source follow-up: typed preflight and private core now accept
exact two-position Serde struct sequences in declaration order
`[task_id, text]`, including explicit null values. Too few/many positions
and wrong types remain 422; projected string NUL retains conservative
501. Known object duplicates/missing fields unchanged. Deferred pure
fixture expanded, not executed; default transport remains held.
