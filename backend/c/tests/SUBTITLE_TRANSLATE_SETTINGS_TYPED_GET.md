# Complete translation settings GET Value qualification

Source-first comparison:

- Rust `subtitle_translate_settings_v1::{read,view,selected_view,router}`
  deserializes `subtitle.translate`, then `settings::effective` deserializes
  `subtitle.auto_profile`, then `providers::read_catalog` deserializes
  `subtitle.model_providers`. The catalog's 200-provider limit is only
  checked after all three complete reads, including unrelated/unknown fields.
  This remains true when the selected provider/model is missing or empty.
- Missing rows become an empty object; JSON null/scalars/arrays keep their
  historical fallback behavior. The base view and provider projection retain
  their original opaque Value handling, ordering, and 65-field response.
- Rust SQLx Value decode errors are `AppError::Database`, masking details as
  generic HTTP 500. The existing C GET uses the same generic detail. Neither
  provider resolution/decryption nor network calls are needed by this read.
- Frontend callers: `src/web/src/api/{translate,subtitle}.ts` and
  `SettingsReviewPage.tsx`. The JSONB schema is non-null
  (`rust/migrations/20261122000006_settings.sql`). Existing C browser/HMAC
  routing, defaults, projection and PUT behavior are untouched.

The existing one-statement C snapshot now qualifies all three Values in
ordered rows before returning the raw bounded text. Each uses the existing
4 MiB limit, the Rust Value depth boundary (container at depth 127 rejected)
and numeric guards: PostgreSQL finite values with magnitude >=1e309 are
known invalid for Rust; magnitudes >1e308 within that range are conservative
holds, not claimed invalid for Rust. The 4 MiB cap is also conservative. No
partial DTO is returned. These SQL checks/materialization do not bound
PostgreSQL peak RAM or I/O. No new secret reads, provider resolution,
production access, writes, schema, route, or gate changes.

The differential fixture exercises both actual browser and internal-service
HMAC entry points against a disposable PostgreSQL instance, original Rust
and new C binaries. In addition to prior normal/error cases, it checks
all three Value roots, nested unknown depth boundaries, positive/negative
overflow, conservative holds, catalog precedence, unchanged DB and no
synthetic-key disclosure. Run:

```sh
python3 -B -u backend/c/tests/subtitle_translate_settings_differential.py
python3 -B -u backend/c/tests/subtitle_translate_settings_write_differential.py
```

Use only isolated fixture credentials/data. No route parity status promotion:
Rust uses sequential statements while C keeps its pre-existing coherent
single snapshot; framework error transport/raw ingress and other contracts
remain separate.
