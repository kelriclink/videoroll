#define _POSIX_C_SOURCE 200809L
#include "videoroll/config.h"
#include "videoroll/local_embedding_execution.h"
#include "local_inference_transport.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static bool called;

/* Only the inference transport is replaced: real model-root resolution,
 * traversal checks, model locks, required files and reply decoding run. */
vr_native_reply vr_native_inference_request(const char *request, size_t length,
        int64_t deadline, const atomic_bool *cancel, vr_json_document **result,
        vr_json_value *value, vr_error *error) {
    (void)deadline;
    (void)cancel;
    yyjson_doc *doc = yyjson_read(request, length, 0);
    assert(doc);
    const char *path = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "model_path"));
    const char *expected = getenv("VR_TEST_EXPECTED_MODEL_PATH");
    assert(path && expected && !strcmp(path, expected));
    yyjson_doc_free(doc);
    static const char reply[] = "{\"embedding\":[1,0]}";
    assert(vr_json_parse(reply, sizeof(reply) - 1U, 1024U, result, error));
    *value = vr_json_root_value(*result);
    called = true;
    return VR_NATIVE_REPLY_OK;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const char *dir = !strcmp(argv[1], "configured") ? vr_config_embedding_model_root() : argv[1];
    bool expected = !strcmp(argv[2], "true");
    vr_embedding_vector vector;
    vr_error error;
    vr_embed_exec_outcome outcome = vr_local_embedding_execute(dir, "synthetic-model",
        "openvino:CPU", 1., 2U, "hello", 5U, 0, NULL, &vector, &error);
    assert(called == expected);
    assert(outcome == (expected ? VR_EMBED_EXEC_OK : VR_EMBED_EXEC_FAILED));
    if (expected) assert(vector.count == 2U && vector.values[0] == 1.f);
    return 0;
}
