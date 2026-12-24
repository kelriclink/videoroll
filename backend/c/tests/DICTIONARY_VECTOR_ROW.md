# Dormant synthetic vector-aware dictionary promotion row

Original `rust/src/subtitle_dictionary_v1.rs::{Entry::value,PromoteRequest,
allow_write,knowledge_normalize_term,promote}`, the original knowledge
item INSERT/UPDATE bind fields, schema `rust/tests/bootstrap_legacy_for_integration.sql`,
`subtitle_embedding_infer_v1::{load_db,embed_text,embed,hash_text,model_key,
vector_literal}` and frontend `DictionaryPage.tsx::promoteEntry`. Current
C `subtitle_dictionary.c::promote_no_key_write` projects a subset for
actual no-key fallback; the vector-aware row binding remains unimplemented.
This standalone fixture does not change that route or transaction.

Typed fictional request gate exact true/1 then confidence finite0..1
(default0.85), then injected Entry lookup (404 absent). `Entry::value`
filters translations to nonblank strings preserving order, then handler
selects first nonblank and trims (400 if none), before settings load.
Synthetic prior settings load qualification only. Original trimmed term
and normalized lowercase split whitespace/hyphen/underscore (not colon
or slash), target blank -> zh, entry domain blank -> rag_domain then trim,
definition blank -> POS then trim, aliases string-only trim+drop blanks.
Unlike general create raw aliases, these trimmed aliases feed the hash.
Vector success is accepted hypothetical binary32 vector of exact dimensions
(finite, local nonzero), using actual existing knowledge-vector-bind helper,
which invokes existing text/hash/literal cores without provider. Injected
Unavailable only: OpenAI promotion fallback null literal/empty model/hash,
local propagated502 (original OpenAI catches any embedding error; narrower
injected outcome subset). No fake failed transport or provider invocation.

After embedding, source_name exact nonempty -> else source_slug if string
(even empty) -> dictionary; source_url exact nonempty -> else license_url
if string (even empty) -> empty. No trim for provenance; license/attribution
string default empty. `dictionary_entry_id` is prequalified canonical
fictional request UUID, not a newly allocated or real queried ID. Original
confidence max(quality as_f64/default0, request) then clamp0..1 (signed-zero
ties take the second operand in the pinned Rust source run and clamp
preserves in-range -0.0; strict float sign checked) and original
status trim default approved. Output entire internal row bind fields only,
no created ID/timestamp/SQL/transaction or live response. No actual DB,
config/credentials, model/provider, files/host, network, route or registry.

C uses existing `vr_knowledge_term_trim`, `_normalize`, `_aliases_json` and
B47 `vr_knowledge_vector_bind` with the already-trimmed promotion fields.
Conservative hold blank term (B47 qualified generic term; original promote
can contain an empty term), NUL in bound strings, invalid shape/premise,
field<=65536, normalized Value depth64/nodes8192/string bytes1MiB,
B47 model/vector/text/alias bounds. Already-materialized normalized
Value and typed confidence/quality fixture numbers, no raw JSON/Serde/DB
row decode parity. Uses existing qualified ICU normalizer; no universal
claim of every Unicode-version-sensitive case. Synthetic fallback optional
field variants exercise original Value projection (actual typed Entry
normally string fields). No actual alias source URL interpreted. Ready
status0 internal row only, not HTTP success. EXCLUDE_FROM_ALL test-only
target links existing pure helpers via static library.

Source oracle extracts original Entry translation filter, gate, confidence,
first translation, field/alias normalization, vector/fallback/metadata
projection up to first transaction and exact hash/model/literal helpers.
Only settings/entry lookup/vector outcomes injected, source oracle never
executes SQL/model. Tests all qualified exact output rows/error mappings,
trim/default/fallback and provenance exact empty, quality clamp, vector
success and fallback, Unicode known cases, conservative holds and
unreached errors. Run with compatible `VIDEOROLL_SERDE_JSON_RLIB`,
`VIDEOROLL_SHA2_RLIB`, `VIDEOROLL_HEX_RLIB` and
`python3 -B backend/c/tests/dictionary_vector_row_differential.py <binary>`.
