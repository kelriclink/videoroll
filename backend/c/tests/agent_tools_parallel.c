#include "videoroll/agent_parallel.h"
#include <assert.h>
#include <libpq-fe.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static yyjson_doc *parse(const char *v) { return yyjson_read(v, strlen(v), 0); }
static atomic_int calls;
static yyjson_doc *model(void *ctx, yyjson_mut_val *messages, vr_error *error) {
    (void)ctx;
    (void)error;
    atomic_fetch_add(&calls, 1);
    const char *s = yyjson_mut_get_str(yyjson_mut_obj_get(yyjson_mut_arr_get(messages, 1), "content"));
    if (strstr(s, "\"evidence\":"))
        return parse("{\"supported\":true,\"context_consistent\":true,\"should_write\":true,\"should_"
                     "auto_approve\":true,\"confidence\":0.9,\"reason\":\"approved "
                     "evidence\",\"evidence_ids\":[\"47c14c30-5dfb-4c15-a19e-c183481c8853\"]}");
    if (strstr(s, "local_context"))
        return parse("{\"terms\":[{\"term\":\"Rust\",\"category\":\"proper_noun\",\"scope\":\"global\","
                     "\"priority\":0.9,\"need_rag\":true},{\"term\":\"PCB\",\"category\":\"acronym\","
                     "\"scope\":\"global\",\"need_rag\":true}]}");
    if (strstr(s, "\"term\":\"Rust\"")) {
        if (strstr(s, "\"additional_lookup_allowed\":true"))
            return parse("{\"action\":\"search_knowledge\",\"query\":\"Rust compiler\"}");
        return parse("{\"action\":\"finish\",\"target\":\"Rust 语言\"}");
    }
    return parse("{\"target\":\"错误翻译\"}");
}
static void run_sql(PGconn *db, const char *sql) {
    PGresult *r = PQexec(db, sql);
    if (PQresultStatus(r) != PGRES_COMMAND_OK) {
        fprintf(stderr, "%s", PQerrorMessage(db));
        abort();
    }
    PQclear(r);
}
void test_parallel(PGconn *db, vr_agent_tools *tools, vr_agent_job *job) {
    run_sql(db, "ALTER TABLE pipeline_runs ADD COLUMN research_state text DEFAULT 'running', ADD "
                "COLUMN research_plan jsonb, ADD COLUMN research_run_id uuid DEFAULT "
                "'fdd0fa16-d9cd-421c-8d3f-972cc8d8faaa', ADD COLUMN updated_at timestamptz, ADD COLUMN "
                "research_finished_at timestamptz, ADD COLUMN research_result jsonb;UPDATE "
                "pipeline_runs SET research_plan=jsonb_build_object('deadline_ms',(extract(epoch from "
                "clock_timestamp())*1000)::bigint+60000,'fingerprint','test');CREATE TABLE "
                "translation_agent_runs(id uuid PRIMARY KEY, agent_type text,status text,task_id "
                "text,target_lang text,domain text,checkpoint jsonb,checkpoint_version "
                "int,checkpointed_at timestamptz,error text,finished_at timestamptz,updated_at "
                "timestamptz,parent_agent_run_id uuid,term text,normalized_term text,query text,result "
                "jsonb,knowledge_item_id uuid); CREATE TABLE translation_agent_events(id uuid,run_id "
                "uuid,kind text,action text,status text,event jsonb)");
    run_sql(
        db,
        "ALTER TABLE translation_knowledge_items ADD COLUMN title text DEFAULT '', ADD COLUMN content "
        "text DEFAULT '',ADD COLUMN sources jsonb,ADD COLUMN created_by text;INSERT INTO "
        "translation_knowledge_items(id,item_type,term,normalized_term,translation,description,domain,"
        "status,target_lang,updated_at) VALUES('47c14c30-5dfb-4c15-a19e-c183481c8853','term','Rust "
        "compiler','rust compiler','Rust 编译器','Rust 语言','','approved','zh',now())");
    vr_model_provider provider = {
        .id = "fixture", .model = "fixture", .endpoint = "https://example.invalid"};
    yyjson_doc *base = parse("{\"prompt\":\"\",\"evidence_ids\":[]}");
    vr_error e;
    vr_agent_parallel p = {.tools = tools,
                           .job = job,
                           .steps = 3,
                           .parallelism = 2,
                           .source = "PCB and Rust",
                           .provider = &provider,
                           .run_id = "fdd0fa16-d9cd-421c-8d3f-972cc8d8faaa",
                           .fingerprint = "test",
                           .base = yyjson_doc_get_root(base),
                           .blocking = true,
                           .learn_pending = true,
                           .model = model};
    for (int i = 0; i < 2; i++) {
        yyjson_doc *out = vr_agent_parallel_run(&p, &e);
        if (!out)
            fprintf(stderr, "parallel: %s\n", e.message);
        assert(out && atomic_load(&calls) == 5);
        yyjson_val *root = yyjson_doc_get_root(out);
        assert(yyjson_arr_size(yyjson_obj_get(root, "terms")) == 1 &&
               yyjson_equals_str(yyjson_ptr_get(root, "/terms/0/source"), "Rust"));
        const char *prompt = yyjson_get_str(yyjson_ptr_get(root, "/context/prompt"));
        assert(prompt && strstr(prompt, "Rust → Rust 语言") && strstr(prompt, "电路板") &&
               !strstr(prompt, "错误翻译"));
        if (!i)
            assert(yyjson_equals_str(yyjson_ptr_get(root, "/knowledge_learning/1/status"), "pending"));
        run_sql(
            db,
            "DO $$ BEGIN IF (SELECT count(*) FROM translation_knowledge_items WHERE created_by='agent' "
            "AND status='pending' AND normalized_term='rust' AND jsonb_array_length(sources)=1)<>1 "
            "THEN RAISE EXCEPTION 'missing pending'; END IF; END $$");
        yyjson_doc_free(out);
        run_sql(db,
                "DO $$ BEGIN IF (SELECT checkpoint->>'knowledge_calls' FROM translation_agent_runs "
                "WHERE agent_type='rag_master') IS DISTINCT FROM '3' OR (SELECT count(*) FROM "
                "translation_agent_runs WHERE status='succeeded')<>3 THEN RAISE EXCEPTION 'bad "
                "parallel ledger'; END IF;END $$; UPDATE pipeline_runs SET research_state='running'");
    }
    yyjson_doc_free(base);
    puts("PASS parallel specialists, one extra lookup, reviewed suppression, reuse and ledger");
}
