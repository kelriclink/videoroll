#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_runtime_internal.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#define ID(n) "00000000-0000-4000-8000-00000000000" #n
#define CHECK(test)                                                                                          \
    do {                                                                                                     \
        if (!(test)) {                                                                                       \
            fprintf(stderr, "%d: %s: %s\n", __LINE__, #test, err.message);                                   \
            abort();                                                                                         \
        }                                                                                                    \
    } while (0)
static vr_error err;
static vr_agent_runtime a;
static vr_agent_run run = {ID(3), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
static yyjson_doc *json(const char *s) {
    yyjson_doc *d = yyjson_read(s, strlen(s), 0);
    assert(d);
    return d;
}
static void sql(const char *stmt) {
    vr_db_result *r = NULL;
    CHECK(vr_db_query_params(a.db, stmt, 0, NULL, &r, &err));
    if (vr_db_result_rows(r)) {
        const char *v = vr_db_result_value(r, 0, 0, NULL);
        if (!v || strcmp(v, "t")) {
            fprintf(stderr, "failed: %s\n", stmt);
            abort();
        }
    }
    vr_db_result_free(r);
}
static void *waiter(void *arg) {
    vr_error e = {0};
    assert(!vr_agent_reserve_model_tokens(arg, &run, 1, 1, NULL, &e) && e.code == VR_ERROR_CONFLICT);
    return NULL;
}
static void fence_test(void) {
    CHECK(vr_agent_lease(&a, &err));
    sql("UPDATE operation_inbox SET lease_token='" ID(6) "'");
    assert(!vr_agent_reserve_model_tokens(&a, &run, 1, 1, NULL, &err) && err.code == VR_ERROR_CONFLICT);
    vr_agent_runtime old = a;
    a.job.lease_token = ID(6);
    CHECK(vr_agent_reserve_model_tokens(&a, &run, 30, 20, NULL, &err));
    CHECK(vr_agent_reserve_model_tokens(&a, &run, 25, 25, NULL, &err));
    assert(!vr_agent_reserve_model_tokens(&a, &run, 1, 1, NULL, &err) && err.code == VR_ERROR_UNAVAILABLE);
    assert(!vr_agent_reserve_model_tokens(&a, &run, UINT64_MAX, 1, NULL, &err));
    sql("SELECT research_plan->>'token_reserved'='100' FROM pipeline_runs");
    uint64_t price = 42;
    yyjson_doc *u = json("{\"prompt_tokens\":30,\"completion_tokens\":25,\"total_tokens\":55}");
    CHECK(vr_agent_observe_model_usage(&a, &run, 50, yyjson_doc_get_root(u), &price, &err));
    sql("SELECT research_plan @> "
        "'{\"token_reserved\":105,\"model_requests_reserved\":2,\"model_requests_observed\":1,\"observed_"
        "total_tokens\":55,\"observed_estimated_cost_microusd\":42}' FROM pipeline_runs");
    assert(!vr_agent_observe_model_usage(&old, &run, 50, yyjson_doc_get_root(u), NULL, &err));
    yyjson_doc_free(u);
    u = json("{\"input_tokens\":1,\"output_tokens\":2,\"total_tokens\":1}");
    CHECK(vr_agent_observe_model_usage(&a, &run, 50, yyjson_doc_get_root(u), NULL, &err));
    assert(!vr_agent_observe_model_usage(&a, &run, 50, yyjson_doc_get_root(u), NULL, &err) &&
           err.code == VR_ERROR_CONFLICT);
    yyjson_doc_free(u);
    sql("SELECT research_plan @> '{\"token_reserved\":105,\"observed_total_tokens\":58}' FROM pipeline_runs");
    a.job.generation = 2;
    assert(!vr_agent_lease(&a, &err));
    a.job.generation = 1;
    a.job.stage = "render";
    assert(!vr_agent_lease(&a, &err));
    a.job.stage = "subtitle";
    run.id[35] = '8';
    assert(!vr_agent_reserve_model_tokens(&a, &run, 1, 1, NULL, &err) && err.code == VR_ERROR_CONFLICT);
    run.id[35] = '3';
    run.fingerprint[0] = 'b';
    assert(!vr_agent_reserve_model_tokens(&a, &run, 1, 1, NULL, &err) && err.code == VR_ERROR_CONFLICT);
    run.fingerprint[0] = 'a';
    sql("UPDATE tasks SET status='canceled',stopped_status='downloaded'");
    assert(!vr_agent_lease(&a, &err));
    sql("UPDATE tasks SET status='downloaded',stopped_status=NULL,runtime_owner='python'");
    assert(!vr_agent_lease(&a, &err));
    sql("UPDATE tasks SET runtime_owner='rust'");
    sql("UPDATE pipeline_runs SET state='paused'");
    assert(!vr_agent_lease(&a, &err));
    sql("UPDATE pipeline_runs SET "
        "state='running',research_plan=research_plan||'{\"deadline_ms\":0,\"token_limit\":1000}'");
    assert(!vr_agent_reserve_model_tokens(&a, &run, 1, 1, NULL, &err) && err.code == VR_ERROR_UNAVAILABLE);
    sql("UPDATE operation_inbox SET lease_until=clock_timestamp()+interval '500 milliseconds'");
    vr_db_transaction *tx = NULL;
    vr_db_result *r = NULL;
    CHECK(vr_db_transaction_begin(a.db, &tx, &err));
    CHECK(vr_db_transaction_query(tx, "SELECT id FROM operation_inbox FOR UPDATE", 0, NULL, &r, &err));
    vr_db_result_free(r);
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, waiter, &a));
    struct timespec delay = {0, 750000000};
    nanosleep(&delay, NULL);
    CHECK(vr_db_transaction_commit(tx, &err));
    assert(!pthread_join(worker, NULL));
    sql("SELECT research_plan->>'token_reserved'='105' FROM pipeline_runs");
    sql("UPDATE operation_inbox SET lease_until=clock_timestamp()+interval '1 minute'");
    sql("UPDATE pipeline_runs SET research_plan=NULL,research_state=NULL,research_run_id=NULL");
}
static int requests, lookups;
static bool identity(const char *kind, const char *endpoint, const char *key, char out[65]) {
    (void)kind;
    (void)endpoint;
    (void)key;
    memset(out, 'b', 64);
    out[64] = 0;
    return true;
}
static char *sample(yyjson_val *cues) {
    (void)cues;
    return strdup("PCB traces");
}
static char *key(const char *kind, const char *q) {
    (void)kind;
    return strdup(q);
}
static yyjson_doc *decode(yyjson_val *env) { return agent_copy(field(env, "reply")); }
static bool request(void *ctx, const vr_model_provider *p, const char *body, size_t n, uint64_t ms,
                    vr_model_result *r, vr_error *e) {
    (void)ctx;
    (void)p;
    (void)e;
    assert(ms && ms <= 60000 && n == strlen(body));
    requests++;
    assert(strstr(body, requests <= 2 ? "\"max_tokens\":1200" : "\"max_tokens\":200") &&
           strstr(body, "json_object"));
    if (requests == 2)
        assert(strstr(body, "source document"));
    r->outcome = VR_MODEL_SUCCESS;
    r->status = 200;
    r->envelope = json(requests == 1 ? "{\"reply\":{\"action\":\"search_knowledge\",\"query\":\" PCB "
                                       "\"},\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}"
                                     : "{\"reply\":{\"action\":\"finish\",\"summary\":\"ok\",\"terms\":[]},"
                                       "\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}");
    return true;
}
static yyjson_doc *retrieve(void *ctx, const vr_agent_job *job, const char *kind, const char *q, uint64_t ms,
                            vr_error *e) {
    (void)ctx;
    (void)job;
    assert(ms && !strcmp(kind, "search_knowledge") && !strcmp(q, "PCB"));
    lookups++;
    if (lookups == 1) {
        vr_error_set(e, VR_ERROR_UNAVAILABLE, "fixture interrupted");
        return NULL;
    }
    return json("[{\"id\":\"" ID(7) "\",\"score\":1,\"title\":\"PCB\",\"scope\":\"global\",\"content\":"
                                    "\"source document\",\"kind\":\"term\"}]");
}
static yyjson_doc *terms(yyjson_val *action, const char *source) {
    (void)source;
    return agent_copy(field(action, "terms"));
}
static yyjson_doc *filter(yyjson_val *v, yyjson_val *glossary, yyjson_val *reviewed) {
    (void)glossary;
    (void)reviewed;
    return agent_copy(v);
}
static yyjson_doc *merge(yyjson_val *base, const char *source, yyjson_val *action, yyjson_val *web,
                         yyjson_val *docs, bool parallel) {
    (void)base;
    (void)source;
    (void)web;
    assert(!parallel && yyjson_equals_str(field(action, "summary"), "ok"));
    if (requests == 2)
        assert(yyjson_arr_size(docs) == 1);
    return json("{\"prompt\":\"merged\",\"digest\":\"digest\",\"evidence_ids\":[]}");
}
static bool mentions(const char *s, const char *term) { return strstr(s, term) != NULL; }
static yyjson_doc *gate(yyjson_val *reply, const char *source, yyjson_val *known) {
    (void)source;
    (void)known;
    return agent_copy(field(reply, "terms"));
}
static bool gate_request(void *ctx, const vr_model_provider *p, const char *body, size_t n, uint64_t ms,
                         vr_model_result *r, vr_error *e) {
    (void)ctx;
    (void)p;
    (void)n;
    (void)e;
    assert(ms && strstr(body, "pre-translation RAG gate"));
    requests++;
    if (requests == 6) {
        r->outcome = VR_MODEL_HTTP_ERROR;
        r->status = 503;
        return true;
    }
    r->outcome = VR_MODEL_SUCCESS;
    r->status = 200;
    r->envelope = json("{\"reply\":{\"terms\":[]}}");
    return true;
}
static void serial_test(void) {
    yyjson_doc *base = json("{\"prompt\":\"base\",\"digest\":\"sha\",\"evidence_ids\":[]}"),
               *empty = json("[]"), *settings = json("{}"), *out = NULL;
    vr_model_provider p = {.model = "model",
                           .api_type = "openai",
                           .reasoning_effort = "default",
                           .endpoint = "https://api.openai.com/v1/chat/completions",
                           .timeout_seconds = 60};
    a.provider = &p;
    a.collection = "fixture";
    a.target_lang = "zh";
    a.domain = "";
    a.query = "PCB";
    a.timeout_seconds = 60;
    a.max_steps = 4;
    a.max_web = 2;
    a.parallelism = 1;
    a.base = yyjson_doc_get_root(base);
    a.known = a.cues = yyjson_doc_get_root(empty);
    a.rag = a.glossary = a.original = yyjson_doc_get_root(settings);
    a.tools = (vr_agent_callbacks){.research_source = sample,
                                   .response_json = decode,
                                   .terms_from_result = terms,
                                   .suppress_conflicts = filter,
                                   .merge_result = merge,
                                   .provider_identity = identity,
                                   .query_key = key,
                                   .retrieve = retrieve,
                                   .request = request};
    assert(!vr_agent_runtime_run(&a, &out, &err) && !out && requests == 1 && lookups == 1);
    sql("SELECT research_state='failed' AND research_plan->>'token_limit'='10000' AND "
        "research_plan#>>'{serial_checkpoint,pending,action}'='search_knowledge' FROM pipeline_runs");
    CHECK(vr_agent_runtime_run(&a, &out, &err));
    assert(requests == 2 && lookups == 2);
    yyjson_doc_free(out);
    sql("SELECT research_state='succeeded' AND research_plan#>>'{serial_checkpoint,knowledge_calls}'='2' AND "
        "research_plan#>>'{serial_checkpoint,model_calls}'='2' AND "
        "research_plan#>'{serial_checkpoint,pending}'='null' AND "
        "research_plan->>'observed_estimated_cost_microusd'='80' AND "
        "research_evidence#>>'{knowledge,0,id}'='" ID(7) "' FROM pipeline_runs");
    sql("SELECT count(*)=2 AND sum(estimated_cost_microusd)=80 AND sum(total_tokens)=30 FROM ai_usage_events "
        "WHERE operation='rag_agent' AND success");
    CHECK(vr_agent_runtime_run(&a, &out, &err));
    assert(requests == 2 && lookups == 2);
    yyjson_doc_free(out);
    p.max_output_tokens = 200;
    sql("INSERT INTO translation_knowledge_items(created_by,native_collection,native_scope,content) "
        "VALUES('rust-v2','fixture','global','before')");
    CHECK(vr_agent_runtime_run(&a, &out, &err));
    assert(requests == 3);
    yyjson_doc_free(out);
    sql("UPDATE translation_knowledge_items SET content='after'");
    CHECK(vr_agent_runtime_run(&a, &out, &err));
    assert(requests == 4);
    yyjson_doc_free(out);
    sql("UPDATE translation_knowledge_items SET native_retain_until=now()-interval '1 second'");
    CHECK(vr_agent_runtime_run(&a, &out, &err));
    assert(requests == 5);
    yyjson_doc_free(out);
    sql("SELECT research_plan->>'model_requests_reserved'='5' AND "
        "research_plan->>'model_requests_observed'='5' FROM pipeline_runs");
    sql("UPDATE pipeline_runs SET "
        "research_state='failed',research_plan=jsonb_set(research_plan,'{serial_checkpoint,revision}','99')");
    assert(!vr_agent_runtime_run(&a, &out, &err) && err.code == VR_ERROR_INVALID_ARGUMENT && !out &&
           requests == 5);
    /* Fresh workflow budget for gate failure, no usage and skip receipts. */
    sql("UPDATE pipeline_runs SET research_plan=NULL,research_state=NULL,research_run_id=NULL");
    a.gate = true;
    a.tools.mentions = mentions;
    a.tools.gate_candidates = gate;
    a.tools.request = gate_request;
    assert(!vr_agent_runtime_run(&a, &out, &err) && err.code == VR_ERROR_UNAVAILABLE && requests == 6);
    sql("SELECT count(*)=1 FROM ai_usage_events WHERE NOT success AND status_code=503 AND "
        "error_type='HttpError'");
    CHECK(vr_agent_runtime_run(&a, &out, &err));
    assert(requests == 7 && lookups == 2);
    yyjson_doc_free(out);
    sql("SELECT research_result->>'gate_skipped_research'='true' AND research_plan->>'gate_completed'='true' "
        "AND research_plan->>'model_requests_observed'='0' AND research_plan->>'model_requests_reserved'='2' "
        "AND (research_plan->>'token_reserved')::int>400 FROM pipeline_runs");
    yyjson_doc_free(empty);
    yyjson_doc_free(settings);
    yyjson_doc_free(base);
}
int main(int argc, char **argv) {
    yyjson_doc *out = NULL;
    assert(!vr_agent_runtime_run(&a, &out, &err) && err.code == VR_ERROR_UNAVAILABLE && !out);
    if (argc == 1)
        return 0;
    assert(argc == 2 && strspn(argv[1], "0123456789") == strlen(argv[1]) && strlen(argv[1]) <= 5);
    char url[150];
    snprintf(url, sizeof url, "postgresql://postgres:fixture@127.0.0.1:%s/videoroll_test", argv[1]);
    CHECK(vr_db_pool_open(url, 3, 3, &a.db, &err));
    a.enabled = true;
    a.job = (vr_agent_job){ID(4), ID(5), ID(2), ID(1), "subtitle", 1};
    fence_test();
    serial_test();
    vr_db_pool_close(a.db);
    puts("PASS agent runtime: lease, expiry under lock, reservation/observation, pending restart, evidence, "
         "cache and corpus revision");
    return 0;
}
