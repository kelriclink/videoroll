#include "videoroll/agent_runtime_internal.h"
#include "videoroll/agent_verification.h"
#include "videoroll/crypto.h"
#include <openssl/evp.h>
#include <inttypes.h>
#include <stdio.h>

static const char *col(vr_db_result *r, size_t i) { return vr_db_result_value(r, 0, i, NULL); }
static bool one(vr_db_transaction *tx, const char *sql, int n, const char **p, vr_db_result **out,
                vr_error *e) {
    vr_db_result *r = NULL;
    if (!vr_db_transaction_query(tx, sql, n, p, &r, e))
        return false;
    bool ok = vr_db_result_rows(r) == 1;
    if (ok && out)
        *out = r;
    else
        vr_db_result_free(r);
    return ok || agent_conflict(e);
}
static bool enabled(const vr_agent_runtime *a, vr_error *e) {
    if (!a || !a->enabled)
        return agent_unavailable(e, "C research runtime disabled");
    const vr_agent_job *j = &a->job;
    if (!a->db || !j->id || !j->lease_token || !j->workflow_id || !j->task_id || !j->stage)
        return agent_error(e, VR_ERROR_INVALID_ARGUMENT, "incomplete research job");
    return true;
}
/* Same lock order as parallel::fenced. The last read must occur AFTER the
 * operation lock: a lease can expire while SELECT FOR UPDATE is blocked. */
static vr_db_transaction *fenced(const vr_agent_runtime *a, vr_error *e) {
    if (!enabled(a, e))
        return NULL;
    const vr_agent_job *j = &a->job;
    char gen[24];
    snprintf(gen, sizeof gen, "%" PRId64, j->generation);
    const char *p[] = {j->task_id, j->workflow_id, gen, j->stage, j->id, j->lease_token};
    vr_db_transaction *tx = NULL;
    if (!vr_db_transaction_begin(a->db, &tx, e))
        return NULL;
    if (one(tx,
            "SELECT id FROM tasks WHERE id=$1 AND runtime_owner='rust' AND status::text<>'canceled' AND "
            "stopped_status IS NULL FOR UPDATE",
            1, p, NULL, e) &&
        one(tx,
            "SELECT id FROM pipeline_runs WHERE task_id=$1 AND id=$2 AND generation=$3 AND current_stage=$4 "
            "AND engine='rust-v2' AND state='running' FOR UPDATE",
            4, p, NULL, e) &&
        one(tx,
            "SELECT id FROM operation_inbox WHERE task_id=$1 AND workflow_id=$2 AND generation=$3 AND "
            "stage=$4 AND id=$5 AND lease_token=$6 AND runtime_engine='rust-v2' AND status='running' FOR "
            "UPDATE",
            6, p, NULL, e) &&
        one(tx, "SELECT id FROM operation_inbox WHERE id=$1 AND lease_until>clock_timestamp()", 1, p + 4,
            NULL, e))
        return tx;
    vr_db_transaction_rollback(tx);
    return NULL;
}
bool vr_agent_lease(const vr_agent_runtime *a, vr_error *e) {
    vr_db_transaction *tx = fenced(a, e);
    return tx && vr_db_transaction_commit(tx, e);
}
static bool valid_run(const vr_agent_run *run, vr_error *e) {
    return (run && run->id[0] && !run->id[36] && !run->fingerprint[64] && strlen(run->fingerprint) == 64) ||
           agent_conflict(e);
}
static uint64_t sat(uint64_t x, uint64_t y) { return UINT64_MAX - x < y ? UINT64_MAX : x + y; }
static uint64_t count(yyjson_val *plan, const char *key) { return yyjson_get_uint(field(plan, key)); }
static bool ledger(const vr_agent_runtime *a, const vr_agent_run *run, uint64_t in, uint64_t out,
                   uint64_t reserved, yyjson_val *usage, const uint64_t *price, uint64_t *remaining,
                   vr_error *e) {
    if (!valid_run(run, e))
        return false;
    vr_db_transaction *tx = fenced(a, e);
    if (!tx)
        return false;
    vr_db_result *row = NULL;
    yyjson_doc *doc = NULL;
    yyjson_mut_doc *patch = NULL;
    char *json = NULL;
    bool ok = false;
    const char *p[] = {a->job.workflow_id, run->id, run->fingerprint, NULL};
    if (!one(tx,
             "SELECT research_plan::text,(extract(epoch FROM clock_timestamp())*1000)::bigint FROM "
             "pipeline_runs "
             "WHERE id=$1 AND research_run_id=$2 AND research_state='running' AND "
             "research_plan->>'fingerprint'=$3",
             3, p, &row, e))
        goto done;
    doc = yyjson_read(col(row, 0), strlen(col(row, 0)), 0);
    yyjson_val *plan = yyjson_doc_get_root(doc);
    uint64_t now = strtoull(col(row, 1), NULL, 10), deadline = count(plan, "deadline_ms");
    if (!usage && (!yyjson_is_uint(field(plan, "deadline_ms")) || deadline <= now)) {
        agent_unavailable(e, "research total deadline exhausted");
        goto done;
    }
    if (remaining)
        *remaining = deadline - now;
    if (!usage && !in && !out) {
        ok = true;
        goto done;
    }
    if (!yyjson_is_uint(field(plan, "token_limit")) || !yyjson_is_uint(field(plan, "token_reserved"))) {
        agent_conflict(e);
        goto done;
    }
    uint64_t used = count(plan, "token_reserved"), limit = count(plan, "token_limit"),
             calls = count(plan, "model_requests_reserved");
    patch = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(patch);
    if (!o) {
        agent_oom(e);
        goto done;
    }
    yyjson_mut_doc_set_root(patch, o);
#define ADD(k, x)                                                                                            \
    if (!yyjson_mut_obj_add_uint(patch, o, k, sat(count(plan, k), x))) {                                     \
        agent_oom(e);                                                                                        \
        goto done;                                                                                           \
    }
    if (!usage) {
        if (used > limit || in > limit - used || out > limit - used - in) {
            agent_unavailable(e, "research token reservation exhausted");
            goto done;
        }
        ADD("token_reserved", in + out)
        ADD("model_requests_reserved", 1)
    } else {
        uint64_t total = sat(in, out);
        if (yyjson_is_uint(field(usage, "total_tokens")) && count(usage, "total_tokens") > total)
            total = count(usage, "total_tokens");
        if (count(plan, "model_requests_observed") >= calls) {
            agent_conflict(e);
            goto done;
        }
        ADD("model_requests_observed", 1)
        ADD("observed_input_tokens", in)
        ADD("observed_output_tokens", out)
        ADD("observed_total_tokens", total)
        ADD("token_reserved", total > reserved ? total - reserved : 0)
        if (price) {
            ADD("model_requests_priced", 1) ADD("observed_estimated_cost_microusd", *price)
        }
    }
#undef ADD
    p[3] = json = yyjson_mut_write(patch, 0, NULL);
    if (!json) {
        agent_oom(e);
        goto done;
    }
    ok = one(tx,
             "UPDATE pipeline_runs SET research_plan=research_plan||$4::jsonb,updated_at=now() "
             "WHERE id=$1 AND research_run_id=$2 AND research_state='running' AND "
             "research_plan->>'fingerprint'=$3 RETURNING id",
             4, p, NULL, e);
done:
    free(json);
    yyjson_mut_doc_free(patch);
    yyjson_doc_free(doc);
    vr_db_result_free(row);
    if (ok)
        return vr_db_transaction_commit(tx, e);
    vr_db_transaction_rollback(tx);
    return false;
}
bool vr_agent_remaining(const vr_agent_runtime *a, const vr_agent_run *r, uint64_t *ms, vr_error *e) {
    return ledger(a, r, 0, 0, 0, NULL, NULL, ms, e);
}
bool vr_agent_reserve_model_tokens(const vr_agent_runtime *a, const vr_agent_run *r, uint64_t in,
                                   uint64_t out, uint64_t *ms, vr_error *e) {
    if (!in && !out)
        return agent_error(e, VR_ERROR_INVALID_ARGUMENT, "empty reservation");
    return ledger(a, r, in, out, 0, NULL, NULL, ms, e);
}
bool vr_agent_observe_model_usage(const vr_agent_runtime *a, const vr_agent_run *r, uint64_t reserved,
                                  yyjson_val *usage, const uint64_t *price, vr_error *e) {
    if (!enabled(a, e))
        return false;
    yyjson_val *in = field(usage, "prompt_tokens"), *out = field(usage, "completion_tokens");
    if (!yyjson_is_uint(in))
        in = field(usage, "input_tokens");
    if (!yyjson_is_uint(out))
        out = field(usage, "output_tokens");
    if (!yyjson_is_uint(in) || !yyjson_is_uint(out))
        return true;
    return ledger(a, r, yyjson_get_uint(in), yyjson_get_uint(out), reserved, usage, price, NULL, e);
}

/* OID namespace UUID v5, matching VideoRoll-Rust-RAG:<workflow uuid>. */
static bool run_uuid(const char *workflow, char id[37]) {
    unsigned char buf[96] = {0x6b, 0xa7, 0xb8, 0x12, 0x9d, 0xad, 0x11, 0xd1,
                             0x80, 0xb4, 0,    0xc0, 0x4f, 0xd4, 0x30, 0xc8},
                  hash[20];
    int n = snprintf((char *)buf + 16, sizeof buf - 16, "VideoRoll-Rust-RAG:%s", workflow);
    if (n < 0 || (size_t)n >= sizeof buf - 16 ||
        !EVP_Digest(buf, (size_t)n + 16, hash, NULL, EVP_sha1(), NULL))
        return false;
    hash[6] = (unsigned char)((hash[6] & 15) | 80);
    hash[8] = (unsigned char)((hash[8] & 63) | 128);
    for (size_t i = 0, j = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            id[j++] = '-';
        snprintf(id + j, 3, "%02x", hash[i]);
        j += 2;
    }
    return true;
}
static yyjson_doc *corpus(const vr_agent_runtime *a, vr_error *e) {
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL, *set = NULL;
    yyjson_doc *d = NULL;
    const char *p[] = {a->job.task_id, a->collection,
                       yyjson_is_true(field(a->original, "enabled")) ? "true" : "false", a->target_lang,
                       a->domain};
    if (!vr_db_transaction_begin(a->db, &tx, e))
        return NULL;
    if (!vr_db_transaction_query(tx, "SET LOCAL statement_timeout='5s'", 0, NULL, &set, e) ||
        !one(tx,
             "SELECT "
             "jsonb_build_array(count(*),COALESCE(sum(hashtextextended(id::text||':'||xmin::text,0)::numeric)"
             ",0)::text) "
             "FROM translation_knowledge_items WHERE (created_by='rust-v2' AND native_collection=$2 AND "
             "(native_scope='global' OR (native_scope='task' AND native_task_id=$1)) AND "
             "(native_retain_until IS NULL OR native_retain_until>now())) "
             "OR ($3::boolean AND native_scope IS NULL AND status IN ('approved','auto_approved') AND "
             "target_lang=$4 AND ($5='' OR domain='' OR domain=$5))",
             5, p, &r, e)) {
        vr_db_transaction_rollback(tx);
    } else if (vr_db_transaction_commit(tx, e)) {
        d = yyjson_read(col(r, 0), strlen(col(r, 0)), 0);
        if (!d)
            agent_oom(e);
    }
    vr_db_result_free(set);
    vr_db_result_free(r);
    return d;
}
static bool fingerprint(const vr_agent_runtime *a, const char *source, char out[65], vr_error *e) {
    yyjson_doc *rev = corpus(a, e);
    if (!rev)
        return false;
    const vr_model_provider *p = a->provider;
    char identity[65];
    unsigned char hash[32];
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    bool ok = false;
    char *raw = NULL, *canon = NULL;
    size_t n = 0;
    if (!o || !a->tools.provider_identity("research", p->endpoint, p->api_key, identity))
        goto done;
    yyjson_mut_doc_set_root(d, o);
#define PUT(k, v)                                                                                            \
    if (!agent_put(d, o, k, v))                                                                              \
    goto done
#define COPY(k, v) PUT(k, (v) ? yyjson_val_mut_copy(d, v) : yyjson_mut_null(d))
#define STR(k, v) PUT(k, yyjson_mut_str(d, v))
    PUT("revision", yyjson_mut_uint(d, 7));
    COPY("corpus_revision", yyjson_doc_get_root(rev));
    STR("provider_credential_identity", identity);
    COPY("original_retrieval", a->original);
    PUT("context_window", p->context_window ? yyjson_mut_uint(d, p->context_window) : yyjson_mut_null(d));
    COPY("glossary", a->glossary);
    PUT("parallelism", yyjson_mut_uint(d, a->parallelism));
    PUT("gate", yyjson_mut_bool(d, a->gate));
    STR("target_lang", a->target_lang);
    PUT("timeout", yyjson_mut_uint(d, a->timeout_seconds));
    STR("source", source);
    COPY("model_provider", field(a->rag, "research_provider_id"));
    COPY("model_id", field(a->rag, "research_model_id"));
    STR("resolved_model", p->model);
    STR("resolved_endpoint", p->endpoint);
    STR("resolved_api_type", p->api_type);
    PUT("resolved_output_tokens",
        p->max_output_tokens ? yyjson_mut_uint(d, p->max_output_tokens) : yyjson_mut_null(d));
    COPY("rag", a->rag);
    STR("query", a->query);
    COPY("evidence_ids", field(a->base, "evidence_ids"));
    COPY("evidence_digest", field(a->base, "digest"));
#undef STR
#undef COPY
#undef PUT
    raw = yyjson_mut_write(d, 0, &n);
    if (!raw || !vr_json_canonicalize_serde(raw, n, 4U * 1024U * 1024U, &canon, &n, e) ||
        !vr_crypto_sha256((unsigned char *)canon, n, hash))
        goto done;
    for (size_t i = 0; i < 32; i++)
        snprintf(out + 2 * i, 3, "%02x", hash[i]);
    ok = true;
done:
    free(raw);
    free(canon);
    yyjson_mut_doc_free(d);
    yyjson_doc_free(rev);
    return ok || agent_error(e, VR_ERROR_INVALID_ARGUMENT, "research fingerprint encoding failed");
}
static const char initial_ck[] =
    "{\"revision\":1,\"model_calls\":0,\"knowledge_calls\":0,\"web_calls\":0,\"gate\":null,\"pending\":null,"
    "\"messages\":[],\"steps\":[],\"knowledge\":[],\"web\":[]}";
static uint64_t number(yyjson_val *v, uint64_t fallback) {
    return yyjson_is_uint(v) ? yyjson_get_uint(v) : fallback;
}
static char *new_plan(const vr_agent_runtime *a, const vr_agent_run *run, yyjson_val *old, bool resume,
                      uint64_t now, uint64_t limit) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    char *s = NULL;
    yyjson_mut_val *o = resume ? yyjson_val_mut_copy(d, old) : yyjson_mut_obj(d);
    if (!o)
        goto done;
    yyjson_mut_doc_set_root(d, o);
    if (!resume) {
        yyjson_val *provider = field(a->rag, "research_provider_id"),
                   *model = field(a->rag, "research_model_id");
        if (!yyjson_mut_obj_add_str(d, o, "fingerprint", run->fingerprint) ||
            !yyjson_mut_obj_add_uint(d, o, "step_limit", a->max_steps) ||
            !agent_put(d, o, "provider_id",
                       provider ? yyjson_val_mut_copy(d, provider) : yyjson_mut_null(d)) ||
            !agent_put(d, o, "requested_model_id",
                       model ? yyjson_val_mut_copy(d, model) : yyjson_mut_null(d)))
            goto done;
    }
    uint64_t end = now + (uint64_t)a->timeout_seconds * 1000, prior = number(field(old, "deadline_ms"), end);
    if (limit < 10000)
        limit = 10000;
    if (limit > 20000000)
        limit = 20000000;
    if (number(field(old, "token_limit"), limit) < limit)
        limit = count(old, "token_limit");
    if (!agent_put(d, o, "deadline_ms", yyjson_mut_uint(d, prior < end ? prior : end)) ||
        !agent_put(d, o, "token_limit", yyjson_mut_uint(d, limit)))
        goto done;
    static const char *keys[] = {"token_reserved",          "model_requests_reserved",
                                 "model_requests_observed", "model_requests_priced",
                                 "observed_input_tokens",   "observed_output_tokens",
                                 "observed_total_tokens",   "observed_estimated_cost_microusd"};
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++)
        if (!agent_put(d, o, keys[i], yyjson_mut_uint(d, number(field(old, keys[i]), 0))))
            goto done;
    s = yyjson_mut_write(d, 0, NULL);
done:
    yyjson_mut_doc_free(d);
    return s;
}
bool vr_agent_begin_run(const vr_agent_runtime *a, const char *source, vr_agent_run *run, yyjson_doc **cached,
                        yyjson_mut_doc **ck, vr_error *e) {
    if (!vr_agent_lease(a, e) || !fingerprint(a, source, run->fingerprint, e))
        return false;
    if (!run_uuid(a->job.workflow_id, run->id))
        return agent_error(e, VR_ERROR_INTERNAL, "research id encoding failed");
    vr_db_transaction *tx = fenced(a, e);
    if (!tx)
        return false;
    vr_db_result *row = NULL, *updated = NULL;
    yyjson_doc *prior = NULL, *settings = NULL, *initial = NULL;
    char *plan = NULL, *known = NULL;
    bool ok = false;
    const char *p[] = {a->job.workflow_id, a->job.task_id, run->id, NULL, NULL, NULL};
    if (!one(
            tx,
            "SELECT coalesce(research_plan,'{}')::text,research_state='succeeded',research_result->'context',"
            "(extract(epoch FROM clock_timestamp())*1000)::bigint,coalesce((SELECT value_json FROM "
            "app_settings WHERE key='subtitle.translate'),'{}') "
            "FROM pipeline_runs WHERE id=$1 AND task_id=$2",
            2, p, &row, e))
        goto done;
    prior = yyjson_read(col(row, 0), strlen(col(row, 0)), 0);
    settings = yyjson_read(col(row, 4), strlen(col(row, 4)), 0);
    if (!prior || !settings) {
        agent_oom(e);
        goto done;
    }
    yyjson_val *old = yyjson_doc_get_root(prior);
    bool same = yyjson_equals_str(field(old, "fingerprint"), run->fingerprint);
    if (same && !vr_db_result_is_null(row, 0, 1) && !strcmp(col(row, 1), "t") &&
        !vr_db_result_is_null(row, 0, 2)) {
        *cached = yyjson_read(col(row, 2), strlen(col(row, 2)), 0);
        yyjson_val *v = yyjson_doc_get_root(*cached);
        ok = text(field(v, "prompt")) && text(field(v, "digest")) && yyjson_is_arr(field(v, "evidence_ids"));
        if (!ok)
            agent_unavailable(e, "RAG saved result corrupted");
        goto done;
    }
    yyjson_val *saved = field(old, "serial_checkpoint");
    bool resume = same && saved && !(a->gate && a->parallelism > 1);
    if (!resume)
        initial = yyjson_read(initial_ck, sizeof initial_ck - 1, 0);
    *ck = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_val_mut_copy(*ck, resume ? saved : yyjson_doc_get_root(initial));
    if (!root) {
        agent_oom(e);
        goto done;
    }
    yyjson_mut_doc_set_root(*ck, root);
    p[3] = plan =
        new_plan(a, run, old, resume, strtoull(col(row, 3), NULL, 10),
                 number(field(yyjson_doc_get_root(settings), "rag_agent_max_total_tokens"), 500000));
    p[4] = known = yyjson_val_write(a->known, 0, NULL);
    p[5] = resume ? "true" : "false";
    if (!plan || !known) {
        agent_oom(e);
        goto done;
    }
    if (!one(tx,
             "UPDATE pipeline_runs SET "
             "research_run_id=coalesce(research_run_id,$3::uuid),research_stage='research',research_state='"
             "running',research_plan=$4::jsonb,"
             "research_evidence=CASE WHEN $6::boolean THEN research_evidence ELSE coalesce((SELECT "
             "jsonb_agg(jsonb_build_object('id',v->'id','score',v->'score','source',v->'source_ref')) FROM "
             "jsonb_array_elements($5::jsonb) v),'[]') END,"
             "research_result=CASE WHEN $6 THEN research_result ELSE '{}'::jsonb "
             "END,research_error=NULL,research_attempts=research_attempts+1,"
             "research_started_at=now(),research_finished_at=NULL,updated_at=now() WHERE id=$1 AND "
             "task_id=$2 AND engine='rust-v2' RETURNING research_run_id",
             6, p, &updated, e))
        goto done;
    snprintf(run->id, sizeof run->id, "%s", col(updated, 0));
    ok = true;
done:
    free(plan);
    free(known);
    yyjson_doc_free(prior);
    yyjson_doc_free(settings);
    yyjson_doc_free(initial);
    vr_db_result_free(row);
    vr_db_result_free(updated);
    if (ok)
        return vr_db_transaction_commit(tx, e);
    vr_db_transaction_rollback(tx);
    return false;
}
/* Progress, receipts and pending action transition in one fenced update.
 * Evidence is a projection, not the full retrieved document text. */
bool vr_agent_save(const vr_agent_runtime *a, const vr_agent_run *run, yyjson_mut_doc *ck, bool progress,
                   yyjson_val *result, yyjson_val *documents, vr_error *e) {
    size_t n = 0;
    char *raw = yyjson_mut_write(ck, 0, &n), *final = NULL, *docs = NULL;
    bool ok = false;
    if (!raw)
        return agent_oom(e);
    if (n > 256 * 1024) {
        agent_unavailable(e, "serial research checkpoint size exhausted");
        goto done;
    }
    if (result && !(final = yyjson_val_write(result, 0, NULL))) {
        agent_oom(e);
        goto done;
    }
    if (documents && !(docs = yyjson_val_write(documents, 0, NULL))) {
        agent_oom(e);
        goto done;
    }
    const char *p[] = {run->id, a->job.workflow_id,          a->job.task_id, run->fingerprint,
                       raw,     progress ? "true" : "false", final,          docs};
    vr_db_transaction *tx = fenced(a, e);
    if (!tx)
        goto done;
    ok = one(
        tx,
        "WITH data AS (SELECT $5::jsonb ck,$7::jsonb final,$6::boolean progress), projections AS ("
        "SELECT *,jsonb_array_length(ck->'steps') n,coalesce((SELECT "
        "jsonb_agg(jsonb_build_object('id',v->'id','score',v->'score')||"
        "CASE WHEN final IS NULL THEN jsonb_build_object('source',v->'source_ref') ELSE '{}'::jsonb END) "
        "FROM jsonb_array_elements($8::jsonb) v),'[]') hits FROM data) "
        "UPDATE vr2_rag_agent_runs SET plan=plan||jsonb_build_object('serial_checkpoint',ck)||CASE WHEN "
        "jsonb_typeof(ck->'gate')='array' THEN "
        "jsonb_build_object('gate_candidates',ck->'gate','gate_completed',true) ELSE '{}'::jsonb END,"
        "evidence=CASE WHEN progress THEN "
        "jsonb_build_object('knowledge',hits,'steps',ck->'steps','web_sources',ck->'web') WHEN final IS NOT "
        "NULL AND NOT (final ? 'gate_skipped_research') THEN "
        "jsonb_build_object('knowledge',hits,'web',ck->'web') ELSE evidence END,"
        "result=CASE WHEN progress THEN jsonb_build_object('step',n-1,'tool_calls',n,'status','researching') "
        "ELSE coalesce(final,result) END,"
        "state=CASE WHEN final IS NULL THEN state ELSE 'succeeded' END,finished_at=CASE WHEN final IS NULL "
        "THEN finished_at ELSE now() END,updated_at=now() FROM projections "
        "WHERE id=$1 AND workflow_id=$2 AND task_id=$3 AND state='running' AND plan->>'fingerprint'=$4 AND "
        "(plan->>'deadline_ms')::bigint>(extract(epoch FROM clock_timestamp())*1000)::bigint RETURNING id",
        8, p, NULL, e);
    if (ok)
        ok = vr_db_transaction_commit(tx, e);
    else
        vr_db_transaction_rollback(tx);
done:
    free(raw);
    free(final);
    free(docs);
    return ok;
}
bool vr_agent_fail(const vr_agent_runtime *a, const vr_agent_run *run, bool conflict, vr_error *e) {
    const char *p[] = {run->id, a->job.workflow_id, a->job.task_id, run->fingerprint,
                       conflict ? "research lease conflict" : "research failed or budget exhausted"};
    vr_db_transaction *tx = fenced(a, e);
    if (!tx)
        return false;
    if (one(tx,
            "UPDATE vr2_rag_agent_runs SET state='failed',error=$5,finished_at=now(),updated_at=now() WHERE "
            "id=$1 AND workflow_id=$2 AND task_id=$3 AND state='running' AND plan->>'fingerprint'=$4 "
            "RETURNING id",
            5, p, NULL, e))
        return vr_db_transaction_commit(tx, e);
    vr_db_transaction_rollback(tx);
    return false;
}
