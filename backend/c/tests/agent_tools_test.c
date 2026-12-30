#define _POSIX_C_SOURCE 200809L
#include "videoroll/agent_tools.h"
#include <assert.h>
#include <libpq-fe.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ROOT yyjson_doc_get_root
#define FIELD yyjson_obj_get
static yyjson_doc *parse(const char *s) {
    yyjson_doc *d = yyjson_read(s, strlen(s), 0);
    assert(d);
    return d;
}
extern char *at_page_text(const char *, size_t, bool);
static void pure(void) {
    char *plain = at_page_text("Fixture\nplain text", 18, false);
    assert(plain && !strcmp(plain, "Fixture plain text"));
    free(plain);
    const char *html =
        "<html><nav>NAV</nav><main><article>Technical evidence in body. This is a sufficiently long "
        "and detailed technical description of an article to serve as a test fixture for structured "
        "article processing. &amp; Source.<script>BAD</script></article></main></html>";
    char *article = at_page_text(html, strlen(html), true);
    assert(article && strstr(article, "Technical evidence") && !strstr(article, "NAV") &&
           !strstr(article, "BAD"));
    free(article);
    assert(!at_page_text(NULL, 1, false) && !at_page_text("a\0b", 3, false) &&
           !at_page_text("\xff", 1, false) && !at_page_text("a", 500001, false));
    char body[21000];
    snprintf(body, sizeof(body), "<main>&#x80;%s</main>", html);
    assert(!at_page_text(body, strlen(body), true));
    snprintf(body, sizeof(body), "<!DOCTYPE html [<!ENTITY x 'text'>]>%s", html);
    assert(!at_page_text(body, strlen(body), true));
    for (size_t i = 0; i < 5001; i++)
        memcpy(body + i * 4, "🌍", 4);
    plain = at_page_text(body, 20004, false);
    assert(plain && strlen(plain) == 20000 && !memcmp(plain, body, 20000));
    free(plain);
    char hash[65];
    assert(vr_agent_provider_identity("search", "fixture", "key1", hash) &&
           !strcmp(hash, "516b9b580d73bb556c024a87c4eb1d931a60bb0ee5dbea741c8ba15c1859c3b7"));
    char *a = vr_agent_query_key("search_web", " Rust  compiler "),
         *b = vr_agent_query_key("search_web", "rust compiler");
    assert(a && b && !strcmp(a, b));
    free(a);
    free(b);
    assert(!vr_agent_query_key("search_web", "test\nquery"));
    yyjson_doc *cues = parse("[{\"text\":\" PCB Rust \"},\"电路板\"]");
    char *source = vr_agent_research_source(ROOT(cues));
    assert(source && !strcmp(source, "PCB Rust\n电路板\nPCB Rust\n电路板"));
    yyjson_doc *envelope =
        parse("{\"choices\":[{\"message\":{\"content\":\"```json\\n{\\\"terms\\\":[{\\\"source\\\":"
              "\\\"PCB\\\",\\\"target\\\":\\\"电路板\\\"},{\\\"source\\\":\\\"pcb\\\",\\\"target\\\":"
              "\\\"重复\\\"},{\\\"source\\\":\\\"invented\\\",\\\"target\\\":\\\"臆造\\\"},{"
              "\\\"source\\\":\\\"Rust\\\",\\\"target\\\":\\\"锈\\\"}]}\\n```\"}}]}");
    yyjson_doc *action = vr_agent_response_json(ROOT(envelope));
    assert(action);
    yyjson_doc *terms = vr_agent_terms_from_result(ROOT(action), source);
    assert(yyjson_arr_size(ROOT(terms)) == 2);
    yyjson_doc *reviewed = parse("[{\"normalized_term\":\"rust\"}]"),
               *glossary = parse("{\"PCB\":\"印刷电路板\"}");
    yyjson_doc *filtered = vr_agent_suppress_conflicts(ROOT(terms), ROOT(glossary), ROOT(reviewed));
    assert(filtered && yyjson_arr_size(ROOT(filtered)) == 0);
    yyjson_doc *base = parse("{\"prompt\":\"上下文\",\"evidence_ids\":[]}"),
               *merged = vr_agent_merge_result(ROOT(base), source, ROOT(action), NULL, NULL, false);
    assert(merged && strstr(yyjson_get_str(FIELD(ROOT(merged), "prompt")), "PCB → 电路板") &&
           yyjson_get_len(FIELD(ROOT(merged), "digest")) == 64);
    yyjson_doc *gate = parse(
                   "{\"terms\":[{\"term\":\"Rust\",\"scope\":\"task\",\"category\":\"proper_noun\","
                   "\"need_rag\":true,\"need_search\":true},{\"term\":\"PCB\",\"scope\":\"global\","
                   "\"category\":\"acronym\",\"priority\":2,\"need_rag\":true,\"need_search\":true}]}"),
               *known = parse("[{\"kind\":\"term\",\"title\":\"PCB\",\"score\":1}]"),
               *selected = vr_agent_gate_candidates(ROOT(gate), source, ROOT(known));
    assert(yyjson_arr_size(ROOT(selected)) == 2 &&
           yyjson_is_false(yyjson_ptr_get(ROOT(selected), "/0/need_search")) &&
           yyjson_is_true(yyjson_ptr_get(ROOT(selected), "/1/need_search")));
    yyjson_doc *extra = parse("{\"action\":\"search_knowledge\",\"query\":\"Rust compiler context\"}");
    yyjson_doc *decision = vr_agent_specialist_decision(ROOT(extra), "Rust compiler", true);
    assert(decision && !vr_agent_specialist_decision(ROOT(extra), "Rust compiler", false) &&
           !vr_agent_specialist_decision(ROOT(extra), "Rust compiler context", true));
    yyjson_doc *list[] = {cues, envelope, action, terms, reviewed, glossary, filtered,
                          base, merged,   gate,   known, selected, extra,    decision};
    for (size_t i = 0; i < sizeof(list) / sizeof(*list); i++)
        yyjson_doc_free(list[i]);
    free(source);
    vr_agent_tools off = {0};
    vr_error e;
    assert(!vr_agent_retrieve(&off, NULL, "search_web", "Rust", 100, &e));
    puts("PASS grounded terms, gate, specialist, provenance, disabled tools");
}
static void sql(PGconn *db, const char *q) {
    PGresult *r = PQexec(db, q);
    if (PQresultStatus(r) != PGRES_COMMAND_OK) {
        fprintf(stderr, "%s\n", PQerrorMessage(db));
        abort();
    }
    PQclear(r);
}
static vr_agent_job job = {"j", "token", "w", "t", "subtitle", 1};
static void *worker(void *ctx) {
    vr_error e;
    yyjson_doc *d = vr_agent_retrieve(ctx, &job, "search_web", "Rust C++", 12000, &e);
    if (!d)
        fprintf(stderr, "%s\n", e.message);
    assert(d && yyjson_arr_size(ROOT(d)) == 1 &&
           yyjson_equals_str(yyjson_ptr_get(ROOT(d), "/0/snippet"), "evidence"));
    yyjson_doc_free(d);
    return NULL;
}
void test_parallel(PGconn *, vr_agent_tools *, vr_agent_job *);
static void integration(const char *port, const char *endpoint) {
    assert(strspn(port, "0123456789") == strlen(port) && strlen(port) < 6);
    char uri[256];
    snprintf(uri, sizeof(uri),
             "host=127.0.0.1 port=%s user=postgres dbname=videoroll_test options='-c "
             "search_path=agent_tools_test'",
             port);
    PGconn *db = PQconnectdb(uri);
    assert(PQstatus(db) == CONNECTION_OK);
    sql(db,
        "CREATE SCHEMA agent_tools_test;CREATE TABLE tasks(id text,runtime_owner text,status "
        "text,stopped_status text);INSERT INTO tasks VALUES('t','rust','downloaded',NULL);CREATE TABLE "
        "pipeline_runs(id text,task_id text,generation int,current_stage text,engine text,state "
        "text);INSERT INTO pipeline_runs VALUES('w','t',1,'subtitle','rust-v2','running');CREATE TABLE "
        "operation_inbox(id text,workflow_id text,task_id text,generation int,stage "
        "text,runtime_engine text,status text,lease_token text,lease_until timestamptz,result_json "
        "jsonb);INSERT INTO operation_inbox "
        "VALUES('j','w','t',1,'subtitle','rust-v2','running','token',now()+interval '5 "
        "minutes','{}');CREATE TABLE app_settings(key text primary key,value_json jsonb,version "
        "int,updated_at timestamptz);CREATE TABLE translation_knowledge_items(id uuid,item_type "
        "text,native_scope text,target_lang text,domain text,status text,normalized_term text,term "
        "text,translation text,description text,confidence float,updated_at timestamptz);INSERT INTO "
        "translation_knowledge_items "
        "VALUES(gen_random_uuid(),'term',NULL,'zh','','approved','pcb','PCB','电路板','电子',1,now())");
    vr_agent_tools t = {.enabled = true,
                        .web_enabled = true,
                        .wiki_enabled = true,
                        .original_enabled = true,
                        .target_lang = "zh",
                        .domain = "",
                        .max_web = 4,
                        .conninfo = uri,
                        .endpoint = endpoint,
                        .api_key = "test-key"};
    vr_error e;
    yyjson_doc *d = vr_agent_retrieve(&t, &job, "search_knowledge", "PCB", 5000, &e);
    assert(d && yyjson_arr_size(ROOT(d)) == 1);
    yyjson_doc_free(d);
    yyjson_doc *terms = parse("[{\"source\":\"PCB\"}]");
    d = vr_agent_reviewed(&t, ROOT(terms), &e);
    assert(d && yyjson_arr_size(ROOT(d)) == 1);
    yyjson_doc_free(d);
    yyjson_doc_free(terms);
    test_parallel(db, &t, &job);
    sql(db,
        "CREATE TABLE vr2_knowledge_items(id uuid,kind text,title text,content text,keywords "
        "jsonb,confidence float,scope text,source_ref text,collection text,task_id text,retain_until "
        "timestamptz,updated_at timestamptz);INSERT INTO vr2_knowledge_items "
        "VALUES(gen_random_uuid(),'term','PCB','test','[]',1,'task',NULL,'test','t',NULL,now()),(gen_"
        "random_uuid(),'term','PCB','other task','[]',1,'task',NULL,'test','other',NULL,now())");
    t.native_enabled = true;
    t.collection = "test";
    d = vr_agent_retrieve(&t, &job, "search_knowledge", "PCB", 5000, &e);
    assert(d && yyjson_arr_size(ROOT(d)) == 2 &&
           yyjson_equals_str(yyjson_ptr_get(ROOT(d), "/1/content"), "test"));
    yyjson_doc_free(d);
    t.original_enabled = false;
    sql(db, "DELETE FROM vr2_knowledge_items;INSERT INTO vr2_knowledge_items "
            "SELECT gen_random_uuid(),kind,title,body,kw::jsonb,c,'global',NULL,'test',NULL,NULL,"
            "now()-age*interval '1 second' FROM (VALUES "
            "('term','a','x','[\"PCB\"]',1,2),('term','b','x','[\"PCB\"]',1,1),"
            "('doc','x',repeat(' ',10000)||'PCB','[]',1,3),('term','z','x','[]',0.5,4),"
            "('term','q','x','[]',0.4,5),('doc','PCB',repeat('🌍',700),'[]',0.5,6)) "
            "v(kind,title,body,kw,c,age)");
    d = vr_agent_retrieve(&t, &job, "search_knowledge", "PCB", 5000, &e);
    assert(d && yyjson_arr_size(ROOT(d)) == 5);
    const char *titles[] = {"b", "a", "PCB", "x", "z"};
    const double scores[] = {0.93, 0.93, 0.5, 0.15, 0.04};
    for (size_t i = 0; i < 5; i++) {
        yyjson_val *hit = yyjson_arr_get(ROOT(d), i);
        assert(yyjson_equals_str(FIELD(hit, "title"), titles[i]));
        assert(fabs(yyjson_get_num(FIELD(hit, "score")) - scores[i]) < 1e-6);
    }
    assert(yyjson_get_len(yyjson_ptr_get(ROOT(d), "/2/content")) == 650 * 4);
    yyjson_doc_free(d);
    pthread_t p[2];
    for (int i = 0; i < 2; i++)
        assert(!pthread_create(&p[i], NULL, worker, &t));
    for (int i = 0; i < 2; i++)
        pthread_join(p[i], NULL);
    worker(&t);
    sql(db, "UPDATE app_settings SET value_json=jsonb_set(value_json,'{entries,0,expires}','0')");
    worker(&t);
    d = vr_agent_retrieve(&t, &job, "wiki_search", "Rust C++", 5000, &e);
    assert(d && yyjson_arr_size(ROOT(d)) == 2 &&
           yyjson_equals_str(yyjson_ptr_get(ROOT(d), "/0/url"), "https://en.wikipedia.org/?curid=11") &&
           yyjson_equals_str(yyjson_ptr_get(ROOT(d), "/0/snippet"), "A text"));
    yyjson_doc_free(d);
    assert(!vr_agent_retrieve(&t, &job, "search_web", "rate", 5000, &e));
    assert(!vr_agent_retrieve(&t, &job, "search_web", "blocked", 5000, &e));
    worker(&t);
    sql(db, "DO $$ BEGIN IF (SELECT result_json#>>'{rag_http_budget,web,used}' FROM operation_inbox) "
            "IS DISTINCT FROM '4' OR EXISTS(SELECT 1 FROM app_settings WHERE value_json::text LIKE "
            "'%test-key%') THEN RAISE EXCEPTION 'ledger/cache'; END IF; END $$;UPDATE operation_inbox "
            "SET status='canceled'");
    assert(!vr_agent_retrieve(&t, &job, "search_web", "Rust C++", 5000, &e) &&
           e.code == VR_ERROR_CONFLICT);
    sql(db, "DROP SCHEMA agent_tools_test CASCADE");
    PQfinish(db);
    puts("PASS durable cache, single-flight, expiry, retry, 429, cancellation, wiki and local "
         "retrieval");
}
int main(int argc, char **argv) {
    pure();
    if (argc == 3)
        integration(argv[1], argv[2]);
    return 0;
}
