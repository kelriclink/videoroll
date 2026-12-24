/* Bounded line driver for fixed marker specimens; no actual request JSON. */
#include "videoroll/model_proxy_result_fixture.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line, vr_mpr_input *in) {
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    uint64_t v[8] = {0};
    bool ok = yyjson_is_arr(root) && yyjson_arr_size(root) == 8U;
    for (size_t i = 0; ok && i < 8U; ++i) {
        yyjson_val *value = yyjson_arr_get(root, i);
        ok = yyjson_is_uint(value);
        if (ok) v[i] = yyjson_get_uint(value);
    }
    yyjson_doc_free(doc);
    /* Restrict values to explicitly supported fixture enums before casting. */
    if (!ok || v[0] > VR_MPR_PADDED_MARKER || v[1] > VR_MPR_PADDED_MARKER ||
        v[2] > VR_MPR_SAVED_PADDED_MARKER || v[3] > 1U || v[4] > VR_MPR_EMPTY_ERROR)
        return false;
    *in = (vr_mpr_input){
        .url = (vr_mpr_marker)v[0], .request_proxy = (vr_mpr_marker)v[1],
        .saved_proxy = (vr_mpr_saved)v[2], .host_qualified = v[3] != 0U,
        .outcome = (vr_mpr_outcome)v[4], .status = v[5],
        .elapsed_hi = v[6], .elapsed_lo = v[7]
    };
    return true;
}

static bool optional(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                     const char *key, const char *str) {
    return str ? yyjson_mut_obj_add_str(doc, obj, key, str)
               : yyjson_mut_obj_add_null(doc, obj, key);
}

static bool emit(const vr_mpr_result *result) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    bool ok = obj != NULL;
    if (ok) {
        yyjson_mut_doc_set_root(doc, obj);
        ok = yyjson_mut_obj_add_bool(doc, obj, "ok", result->ok) &&
             yyjson_mut_obj_add_str(doc, obj, "url", result->url) &&
             optional(doc, obj, "used_proxy", result->used_proxy) &&
             (result->has_status ? yyjson_mut_obj_add_uint(doc, obj, "status_code", result->status)
                                 : yyjson_mut_obj_add_null(doc, obj, "status_code")) &&
             yyjson_mut_obj_add_uint(doc, obj, "elapsed_ms", result->elapsed_ms) &&
             optional(doc, obj, "error", result->error);
    }
    char *encoded = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    ok = encoded && puts(encoded) >= 0;
    free(encoded);
    yyjson_mut_doc_free(doc);
    return ok;
}

int main(void) {
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        /* An overlong specimen is not a second specimen. */
        if (!strchr(line, '\n') && !feof(stdin)) return 2;
        vr_mpr_input input;
        vr_mpr_result result;
        if (!parse(line, &input) || !vr_model_proxy_result_fixture(&input, &result)) {
            if (puts("HOLD") < 0) return 2;
            continue;
        }
        if (!emit(&result)) return 2;
    }
    return ferror(stdin) ? 2 : 0;
}
