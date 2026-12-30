#include "videoroll/agent_parallel_runtime.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ID(n) "00000000-0000-4000-8000-00000000000" #n

static void budget(vr_agent_runtime *rt, yyjson_val *v) {
    vr_agent_run run = {ID(3), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
    vr_error e = {0};
    assert(vr_agent_reserve_model_tokens(rt, &run, 30, 20, NULL, &e));
    assert(vr_agent_reserve_model_tokens(rt, &run, 25, 25, NULL, &e));
    assert(!vr_agent_reserve_model_tokens(rt, &run, 1, 1, NULL, &e) && e.code == VR_ERROR_UNAVAILABLE);
    assert(vr_agent_observe_model_usage(rt, &run, 50, yyjson_arr_get(v, 0), NULL, &e));
    assert(vr_agent_observe_model_usage(rt, &run, 50, yyjson_arr_get(v, 1), NULL, &e));
    assert(!vr_agent_observe_model_usage(rt, &run, 50, yyjson_arr_get(v, 1), NULL, &e) &&
           e.code == VR_ERROR_CONFLICT);
}

int main(int argc, char **argv) {
    assert(argc == 5);
    for (int i = 1; i <= 2; i++)
        assert(strlen(argv[i]) <= 5 && strspn(argv[i], "0123456789") == strlen(argv[i]));
    char url[150], endpoint[100];
    snprintf(url, sizeof url, "postgresql://postgres:fixture@127.0.0.1:%s/videoroll_test", argv[1]);
    snprintf(endpoint, sizeof endpoint, "http://127.0.0.1:%s/v1/chat/completions", argv[2]);
    vr_model_provider provider = {.id = "fixture",
                                  .model = "fixture",
                                  .api_type = "openai",
                                  .endpoint = endpoint,
                                  .reasoning_effort = "default",
                                  .timeout_seconds = 60};
    vr_agent_tools tools = {
        .enabled = true, .conninfo = url, .native_enabled = true, .collection = "fixture"};
    yyjson_doc *input = yyjson_read(argv[3], strlen(argv[3]), 0);
    assert(input);
    yyjson_val *v = yyjson_doc_get_root(input);
    bool parallel = !strcmp(argv[4], "parallel");
    vr_agent_runtime rt = {.enabled = true,
                           .job = {ID(4), ID(5), ID(2), ID(1), "subtitle", 1},
                           .provider = &provider,
                           .collection = "fixture",
                           .target_lang = "zh",
                           .domain = "",
                           .query = "PCB",
                           .timeout_seconds = 60,
                           .max_steps = 4,
                           .max_web = 2,
                           .parallelism = parallel ? 2 : 1,
                           .gate = parallel,
                           .rag = yyjson_obj_get(v, "rag"),
                           .original = yyjson_obj_get(v, "original"),
                           .base = yyjson_obj_get(v, "base"),
                           .cues = yyjson_obj_get(v, "cues"),
                           .known = yyjson_obj_get(v, "known"),
                           .glossary = yyjson_obj_get(v, "glossary"),
                           .tools = {VR_AGENT_ALL_TOOL_CALLBACKS},
                           .ctx = &tools};
    vr_error err = {0};
    assert(vr_db_pool_open(url, 5, 3, &rt.db, &err));
    if (!strcmp(argv[4], "budget")) {
        budget(&rt, v);
        vr_db_pool_close(rt.db);
        yyjson_doc_free(input);
        return 0;
    }
    for (int i = 0; i < 2; i++) {
        yyjson_doc *out = NULL;
        if (!vr_agent_runtime_run(&rt, &out, &err)) {
            fprintf(stderr, "%s: %s\n", argv[4], err.message);
            return 1;
        }
        char *json = yyjson_write(out, 0, NULL);
        puts(json);
        free(json);
        yyjson_doc_free(out);
    }
    vr_db_pool_close(rt.db);
    yyjson_doc_free(input);
    return 0;
}
