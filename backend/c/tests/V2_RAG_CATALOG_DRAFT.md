# B211 protected V2 RAG catalog source draft

Rust `api.rs::protected` merges `rag.rs::router` under /api/v2 and
administrator/internal authorize. Native GET /rag/knowledge, GET and DELETE
/rag/knowledge/{id}, GET /rag/agents/{id}. Compared `rag.rs::list_items /
find / delete / agent_runs`, `KnowledgeItem / AgentRun / ListQuery`,
migration32 `vr2_knowledge_items / vr2_rag_agent_runs` views, original
physical translation_knowledge_items and pipeline_runs. V1 subtitle
knowledge is a distinct public DTO; do not reuse its broad delete or
mutate V1 rows. No route registration or aliases.

List exact collection default translation, optional task UUID, global OR
task id, retain_until absent or strictly future, created_at desc and i64
limit default50 clamp1..200, no added existence check. Direct item get
returns expired records too, 404 only absent native filtered view.
Agents read exact original phase projection (not an independently invented
ledger), workflow id and created_at ascending, no workflow existence check;
empty array when none. All fields include opaque native keywords/embedding
JSON (Rust native values, not forged pgvector) and real/f32 confidence,
optional nulls, Chrono UTC Z fraction; exact field names, no extra business
fields. NaN or infinities on typed f32 serialize null. PostgreSQL float4
shortest representation requires extra_float_digits>=1; actual Ryu/serde
number normalization and historical exceptional values held for testing.
Bounded Value qualification (depth, numeric range, length), typed invalid
and conservative unqualified result distinct, do not silently truncate or
return partial rows. Agent original unbounded list is held above512.
Per-response 8MiB, per-value 512KiB and metadata caps, canonical lowercase
UUID typed subset, no alias/raw extractor claim.

Delete only the filtered native view. Parent source Rust requires exactly
one affected (otherwise not found). Stronger exact row lock first; absent
prewrite snapshot gives404, present verifies exact physical row id/created_by rust-v2/native_scope under
lock before mutation, deletes once and checks exact one affected and both
view and physical record absent (exact UUID only), then
confirmed COMMIT204. No deleting other corpus/task/agent rows, no provider
or file operations; original FK side effects of this exact row remain
original DB schema. Any mutation attempted but failed/zero/suppressed/
readback mismatch/canceled or uncertain COMMIT is DELETE_UNKNOWN, not
known404 or success: void rollback cannot prove no effect. No auto retry.

Private immutable exact authenticated request owner binds DB, typed input
and operation, atomic one-use, constant-false gate before any argument
read/DB/action; no mint or raw auth/route activation. Every transaction independently attests private vr_b211_ DB/role,
exact PG system identifier, random provisioned app_settings marker key/value,
Unix-socket/non-recovery and sole cluster client backend plus own PID.
Clear stats snapshot before identity proof at start and immediately before
mutation and commit; no actual marker or DB creation. Read transaction
READ ONLY with statement_timeout3s, lock_timeout250ms, verified commit
before response publication, owner/cancel recheck. Void rollback or COMMIT
failure taints retained owner, consumed request cannot be reissued. A positively
acknowledged DELETE COMMIT is recorded separately even if late cancel/owner
loss blocks handoff: ACK_HELD confirmed retained evidence, not unknown or retry. This is not an absolute
libpq/pool acquisition cancellation guarantee. No actual DB/query/test,
build/push/status, no model/provider/source URL fetch. POST create/search/
embedding remain untouched for complete native typed vector/provider scope.
Future isolated tests must compare list/filter/order/expiry/get/404, empty
agents and exact timestamps/opaque JSON/f32, nullable values, limits,
auth and typed URI/query extraction, exact delete vs nonnative item,
affected and trigger suppression/readback/commit uncertainty; no production.
