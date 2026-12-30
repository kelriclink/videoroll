#define _POSIX_C_SOURCE 200809L
#include "agent_provider_cache.h"
#include <inttypes.h>
#include <time.h>
#define SHARED "'runtime.rag.public_retrieval.v1'"
uint64_t at_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static bool fail(at_session *s, const char *msg) {
    vr_error_set(s->error, VR_ERROR_UNAVAILABLE, "%s", msg);
    return false;
}
PGresult *at_sql(at_session *s, const char *sql, int n, const char *const *values) {
    if (at_now() >= s->deadline) {
        fail(s, "research deadline exhausted");
        return NULL;
    }
    PGresult *r = PQexecParams(s->db, sql, n, NULL, values, NULL, NULL, 0);
    if (PQresultStatus(r) != PGRES_TUPLES_OK && PQresultStatus(r) != PGRES_COMMAND_OK) {
        PQclear(r);
        fail(s, "research ledger query failed");
        return NULL;
    }
    return r;
}
bool at_exec(at_session *s, const char *sql, int n, const char *const *values) {
    PGresult *r = at_sql(s, sql, n, values);
    if (!r)
        return false;
    bool ok =
        PQresultStatus(r) == PGRES_TUPLES_OK ? PQntuples(r) == 1 : strcmp(PQcmdTuples(r), "0") != 0;
    PQclear(r);
    if (!ok)
        vr_error_set(s->error, VR_ERROR_CONFLICT, "research ledger identity changed");
    return ok;
}
static bool fence(at_session *s, bool lock) {
    const vr_agent_job *j = s->job;
    char gen[32];
    snprintf(gen, sizeof(gen), "%" PRId64, j->generation);
    const char *args[] = {j->task_id, j->workflow_id, gen, j->stage, j->id, j->lease_token};
#define TASK                                                                                           \
    "SELECT id FROM tasks WHERE id=$1 AND runtime_owner='rust' AND status::text<>'canceled' AND "      \
    "stopped_status IS NULL"
#define WORKFLOW                                                                                       \
    "SELECT id FROM pipeline_runs WHERE task_id=$1 AND id=$2 AND generation=$3 AND current_stage=$4 "  \
    "AND engine='rust-v2' AND state='running'"
#define JOB                                                                                            \
    "SELECT id FROM operation_inbox WHERE task_id=$1 AND workflow_id=$2 AND generation=$3 AND "        \
    "stage=$4 AND id=$5 AND lease_token=$6 AND runtime_engine='rust-v2' AND status='running'"
    if (lock &&
        (!at_exec(s, TASK " FOR UPDATE", 1, args) || !at_exec(s, WORKFLOW " FOR UPDATE", 4, args) ||
         !at_exec(s, JOB " FOR UPDATE", 6, args)))
        return false;
    return at_exec(
        s, JOB " AND lease_until>clock_timestamp() AND EXISTS(" TASK ") AND EXISTS(" WORKFLOW ")", 6,
        args);
}
bool at_live(at_session *s) { return fence(s, false); }
bool at_begin(at_session *s) { return at_exec(s, "BEGIN", 0, NULL) && fence(s, true); }
bool at_commit(at_session *s) { return at_live(s) && at_exec(s, "COMMIT", 0, NULL); }
bool at_open(at_session *s, const vr_agent_tools *t, const vr_agent_job *j, uint64_t ms,
             vr_error *error) {
    *s = (at_session){NULL, j, 0, error};
    vr_error_clear(error);
    if (!t || !t->enabled || !t->conninfo || !*t->conninfo || !j || !ms || ms > UINT64_MAX - at_now())
        return fail(s, "research tools disabled or invalid");
    s->deadline = at_now() + ms;
    const char *keys[] = {"dbname", "connect_timeout", NULL}, *vals[] = {t->conninfo, "5", NULL};
    s->db = PQconnectdbParams(keys, vals, 1);
    if (PQstatus(s->db) != CONNECTION_OK || !at_exec(s, "SET statement_timeout='3s'", 0, NULL) ||
        !at_exec(s, "SET idle_session_timeout=0", 0, NULL) || !at_live(s)) {
        PQfinish(s->db);
        s->db = NULL;
        if (!error || !error->code)
            fail(s, "research ledger connection unavailable");
        return false;
    }
    return true;
}
bool at_pause(at_session *s, unsigned ms) {
    while (ms) {
        unsigned part = ms < 250 ? ms : 250;
        if (at_now() + part >= s->deadline)
            return fail(s, "research deadline exhausted");
        struct timespec ts = {0, (long)part * 1000000};
        nanosleep(&ts, NULL);
        if (!at_live(s))
            return false;
        ms -= part;
    }
    return true;
}
/* A charge survives interruption. Do not refund on retries or provider errors. */
bool at_reserve_http(at_session *s, const char *kind, unsigned limit) {
    if (!at_begin(s))
        return false;
    char cap[8];
    snprintf(cap, sizeof(cap), "%u", limit > 4 ? 4 : limit);
    PGresult *r = at_sql(
        s,
        "WITH state AS (SELECT id,coalesce(result_json,'{}') AS doc FROM operation_inbox WHERE id=$1), "
        "ledger AS (SELECT *,coalesce(doc->'rag_http_budget','{}') AS budget FROM state), old AS "
        "(SELECT *,budget->$2::text AS prev FROM ledger), counters AS (SELECT "
        "*,coalesce((prev->>'used')::numeric,0) AS used,least((prev->>'limit')::numeric,$3::numeric) "
        "AS cap FROM old WHERE jsonb_typeof(doc)='object' AND jsonb_typeof(budget)='object' AND (prev "
        "IS NULL OR (jsonb_typeof(prev->'used')='number' AND jsonb_typeof(prev->'limit')='number' AND "
        "prev->>'used' ~ '^[0-9]+$' AND prev->>'limit' ~ '^[0-9]+$'))) UPDATE operation_inbox i SET "
        "result_json=c.doc||jsonb_build_object('rag_http_budget',c.budget||jsonb_build_object($2::text,"
        "jsonb_build_object('used',used+1,'limit',cap))) FROM counters c WHERE i.id=c.id AND used<cap "
        "RETURNING i.id",
        3, (const char *[]){s->job->id, kind, cap});
    if (!r)
        return false;
    bool ok = PQntuples(r) == 1;
    PQclear(r);
    return ok ? at_commit(s) : fail(s, "RAG physical HTTP request budget exhausted or invalid");
}
static int trylock(at_session *s, const char *key) {
    PGresult *r = at_sql(s, "SELECT pg_try_advisory_lock(hashtextextended($1,0))", 1, &key);
    if (!r)
        return -1;
    int held = *PQgetvalue(r, 0, 0) == 't';
    PQclear(r);
    return held;
}
/* Cache lookup precedes health admission, including after the single-flight wait. */
static bool lookup(at_session *s, const char *provider, const char *key, yyjson_doc **out, bool check) {
    PGresult *r = at_sql(
        s,
        "WITH x AS (SELECT coalesce((SELECT value_json FROM app_settings WHERE key=" SHARED
        "),'{\"entries\":[],\"health\":[]}') AS v,extract(epoch from clock_timestamp()) AS t) SELECT "
        "(SELECT e->'value' FROM jsonb_array_elements(v->'entries') e WHERE e->>'key'=$1 AND "
        "(e->>'expires')::numeric>t LIMIT 1),EXISTS(SELECT 1 FROM jsonb_array_elements(v->'health') h "
        "WHERE h->>'provider'=$2 AND (h->>'until')::numeric>t AND (h->>'expires')::numeric>t) FROM x "
        "WHERE jsonb_typeof(v->'entries')='array' AND jsonb_typeof(v->'health')='array'",
        2, (const char *[]){key, provider});
    if (!r)
        return false;
    if (!PQntuples(r)) {
        PQclear(r);
        return fail(s, "invalid RAG shared state");
    }
    bool blocked = *PQgetvalue(r, 0, 1) == 't', hit = !PQgetisnull(r, 0, 0);
    if (hit)
        *out = at_read(PQgetvalue(r, 0, 0));
    PQclear(r);
    if (hit) {
        yyjson_val *a = yyjson_doc_get_root(*out), *v;
        size_t i, n;
        bool valid = yyjson_is_arr(a) && yyjson_arr_size(a) <= 6;
        yyjson_arr_foreach(a, i, n, v) valid = valid && at_string(yyjson_obj_get(v, "title")) &&
                                               at_string(yyjson_obj_get(v, "snippet")) &&
                                               at_string(yyjson_obj_get(v, "url"));
        if (!valid) {
            yyjson_doc_free(*out);
            *out = NULL;
            return fail(s, "invalid cached evidence");
        }
        return true;
    }
    return !check || !blocked || fail(s, "RAG shared provider circuit or cooldown active");
}
static bool record(at_session *s, const char *provider, const char *key, yyjson_doc *docs, unsigned ttl,
                   double cooldown) {
    if (!at_begin(s) ||
        !at_exec(s, "SELECT pg_advisory_xact_lock(hashtextextended(" SHARED ",0))", 0, NULL))
        return false;
    char life[16], delay[32];
    snprintf(life, sizeof(life), "%u", ttl);
    snprintf(delay, sizeof(delay), "%.3f", cooldown);
    char *value = docs ? yyjson_write(docs, 0, NULL) : NULL;
    if (docs && !value)
        return false;
    /* Keep insertion order. A late success must not undo another slot's active cooldown. */
    bool ok = at_exec(
        s,
        "WITH x AS (SELECT coalesce((SELECT value_json FROM app_settings WHERE key=" SHARED
        "),'{\"entries\":[],\"health\":[]}') v,extract(epoch from clock_timestamp()) t),"
        " h AS (SELECT h,ord FROM x,jsonb_array_elements(v->'health') WITH ORDINALITY a(h,ord) WHERE "
        "(h->>'expires')::numeric>t),"
        " old AS (SELECT least(255,coalesce((h->>'failures')::int,0)+1) "
        "failures,coalesce((h->>'until')::numeric,0) until_at FROM x LEFT JOIN h ON h->>'provider'=$1 "
        "LIMIT 1),"
        " entries AS (SELECT e,ord FROM x,jsonb_array_elements(v->'entries') WITH ORDINALITY a(e,ord) "
        "WHERE (e->>'expires')::numeric>t AND ($3::jsonb IS NULL OR e->>'key'<>$2) UNION ALL SELECT "
        "jsonb_build_object('key',$2::text,'expires',t+$4::int,'value',$3::jsonb),999999 FROM x WHERE "
        "$3 IS NOT NULL ORDER BY ord DESC LIMIT 128),"
        " health AS (SELECT h,ord FROM h,x WHERE h->>'provider'<>$1 OR ($3 IS NOT NULL AND "
        "(h->>'until')::numeric>t) UNION ALL SELECT "
        "jsonb_build_object('provider',$1::text,'failures',failures,'until',greatest(until_at,t+$5::"
        "numeric,CASE WHEN failures>=4 THEN t+20 ELSE 0 END),'expires',t+300),999999 FROM x,old WHERE "
        "$3 IS NULL ORDER BY ord DESC LIMIT 32)"
        " INSERT INTO app_settings(key,value_json,version) VALUES(" SHARED
        ",jsonb_build_object('entries',coalesce((SELECT jsonb_agg(e ORDER BY ord) FROM "
        "entries),'[]'),'health',coalesce((SELECT jsonb_agg(h ORDER BY ord) FROM health),'[]')),1) ON "
        "CONFLICT(key) DO UPDATE SET "
        "value_json=excluded.value_json,version=app_settings.version+1,updated_at=now()",
        5, (const char *[]){provider, key, value, life, delay});
    free(value);
    return ok && at_commit(s);
}
yyjson_doc *at_cached(at_session *s, const char *provider, const char *key, unsigned ttl,
                      unsigned slots, at_fetch fetch, void *context) {
    yyjson_doc *out = NULL;
    char lock[180];
    uint64_t end = at_now() + 15000;
    if (!lookup(s, provider, key, &out, false) || out)
        return out;
    snprintf(lock, sizeof(lock), "runtime.rag.query.%s.%s", provider, key);
    for (;;) {
        int held = trylock(s, lock);
        if (held < 0)
            return NULL;
        if (held)
            break;
        if (at_now() >= end)
            goto timeout;
        if (!at_pause(s, 250))
            return NULL;
    }
    for (;;) {
        if (!lookup(s, provider, key, &out, true) || out)
            return out;
        for (unsigned i = 0; i < slots; i++) {
            snprintf(lock, sizeof(lock), "runtime.rag.provider.%s.%u", provider, i);
            int held = trylock(s, lock);
            if (held < 0)
                return NULL;
            if (held)
                goto acquired;
        }
        if (at_now() >= end)
            goto timeout;
        if (!at_pause(s, 250))
            return NULL;
    }
acquired:
    if (!at_live(s) || !lookup(s, provider, key, &out, true) || out)
        return out;
    double cooldown = 0;
    out = fetch(s, context, &cooldown);
    /* A failed reservation leaves the transaction uncommitted. Closing the private session rolls it
     * back. */
    if (PQtransactionStatus(s->db) != PQTRANS_IDLE || !at_live(s) ||
        !record(s, provider, key, out, ttl, cooldown)) {
        yyjson_doc_free(out);
        return NULL;
    }
    return out;
timeout:
    fail(s, "RAG provider admission timeout");
    return NULL;
}
