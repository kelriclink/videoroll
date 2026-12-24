# Agent run list query: ordinary UUID/filter parity

Compare original Rust `subtitle_remaining_v1::{AgentQuery,agent_runs,
agent_row,hydrate_empty_steps}` and serde_urlencoded / uuid 1.29.3.
`task_id: Option<Uuid>` accepts simple 32-hex, hyphenated 36-byte,
braced 38-byte and URN 45-byte forms (URN prefix case-insensitive).
Previous C `query_optional_uuid` accepted only canonical hyphenated
36-byte spelling; source shows legitimate ordinary task query cannot
return the original row list under alternate spelling.

The existing GET agent runs handler now iterates the same bounded
already-decoded query fragments used by agent videos, in source order.
Known duplicate fields reject before parsing duplicate value, unknown
fields remain ignored; typed decimal/bool/UUID extraction precedes
business status trim/control/length and incompatible filters. Reuse
the existing checked decimal and UUID byte parsers; canonicalize only
valid query UUIDs for the unchanged bound SQL filter. Preserve exact
duplicate/int/bool errors where qualified (UUID crate-specific dynamic
diagnostic text remains unqualified; plain400 class only). Existing
URI ingest, raw path matcher, detail path handling, route registry,
auth, DB projection/query/ordering/hydration and read behavior unchanged.
No config, credentials, model, filesystem or network action.

Actual existing dual-entry synthetic PG18 fixture:
```sh
python3 -B -u backend/c/tests/subtitle_agent_runs_differential.py
```
All five tested spellings produce same task-filtered DTO and summary
pagination, alternate missing UUID returns empty. All seven known fields
duplicate rejected in input order, before the duplicate value and later
invalid fields; ignored unknown duplicates preserve list. Old list/detail
DTO, pagination, hydration, timestamps, status/incompatible filters,
auth and unchanged private DB continue. No raw route aliases tested or
changed; no parity status promotion.
