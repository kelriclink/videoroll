# Deterministic force publication review (partial)

Source-first comparison: Rust publish_review.rs run_review, review,
standard_result, settings/normalize_settings, normalized_words, blocked_words,
subtitle_content/plain_subtitle, limited, fingerprint/review_windows,
from_model/review_model_window and ensure_approved; publish_meta.rs
normalized/saved/persist_original and bilibili.rs ArchiveMeta::validate,
legacy_contracts.rs read_task and api.rs authorize; migrations
20261122000015 and 20261123000030; frontend api/publish.ts review(),
contract_actions_v7.py deterministic negative check. Reuse existing C
metadata normalizer, rule normalization, plain subtitle and revision=3
fingerprint instead of an independent serialization.

POST /tasks/{id}/actions/publish_review now supports deterministic disabled
(no persistence) and blocked-word evaluation (exact negative decision only),
normalized metadata and eager saved-file validation/fallback, typed UUID,
MIME and auth. Never emits approval and never resolves a model provider or
credential. Valid model-required request is explicit 501 with no receipt
change. Input-missing in Rust internal review is unreachable through valid
public ArchiveMeta (nonempty title). The existing GET remains read-only.

A bounded off-loop job takes original rule advisory lock then task row lock;
transaction-scoped rules and selected SRT row shared lock are held until
the deterministic negative receipt writes atomically into original tasks
review fields. A task with historic workflows but no Rust ownership cannot
persist review (original owner restriction). Fingerprint covers exact
normalized metadata/rules/full selected SRT text; stale receipts cannot
authorize changed materials. C uses ICU root-locale lowercase and bounded
substring search. Rust checks up to 64MiB SRT; this partial C write path
holds raw SRT >2MiB before allocation (501), leaves GET's original limit
unchanged. Existing raw ingress normalization and HTTP framing remain
production blockers. Detailed malformed JSON Serde line/column diagnostics,
unqualified schema edge cases and model result/config_missing persistence
remain held; no full contract/production claim.

Private PG18 no-network actual Rust/C differential test:
```sh
unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=/path/to/rust-videoroll-v2 python3 backend/c/tests/publish_review_run_differential.py --fixture-netns'
```
Original baseline 14 cases: title/description/Unicode/SRT blocked words,
disabled, missing/invalid metadata, owner/path/auth/MIME/syntax. Actual
paired 18-case extended suite compares responses (checked_at independently
validated current UTC), byte-exact fingerprints, C-first negative write,
force recheck, model-needed held unchanged, eager corrupt saved file,
saved fallback and GET, immediate/deferred transaction failure rollback
and recovery, raw SRT budget. Rust API trace asserts one exec and no
successful external connect; no model/real publish/worker executed.

Final exit 0 also verified a concurrent synthetic rule edit: while the
original advisory lock was held, C health stayed responsive below 1.5s;
waiting force-review read new rules, held model-needed request at 501,
and did not resurrect the cleared old fingerprint. Debug C17 build,
217-route audit and download-progress assertions passed. Inventory changes
only this route to partial. No production touched.

Independent review remediation: before metadata normalization or fingerprint
persistence, scan exact original explicit request bytes (conservatively the
whole body when explicit meta is present) and saved raw file/JSONB text.
Hold501 for real/exponent numbers, lexical negative zero and integer
overflow outside signed/unsigned 64-bit JSON values. Quoted strings are
excluded. This prevents a lossy C numeric serialization from aliasing a
different serde fingerprint. Actual 19-case prior regression plus five
unsafe literals x explicit, saved fallback and eager saved+explicit (all
501, existing review row unchanged); exact nested i64/u64 extrema and
strings resembling numeric tokens matched original fingerprint. No model
or platform call. Debug build and private paired suite exit0.
