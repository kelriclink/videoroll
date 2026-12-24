/* Marker-only batch fixture driver, no live code path. */
#include "videoroll/embedding_virtual_receipts.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse(const char *line, size_t *expected, vr_evr_event events[3], size_t *count) {
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = yyjson_is_arr(root) && yyjson_arr_size(root) == 2U;
    yyjson_val *dim = ok ? yyjson_arr_get(root, 0) : NULL;
    yyjson_val *list = ok ? yyjson_arr_get(root, 1) : NULL;
    ok = ok && yyjson_is_uint(dim) && yyjson_get_uint(dim) <= VR_EMBEDDING_VECTOR_MAX_DIMENSIONS &&
         yyjson_is_arr(list) && yyjson_arr_size(list) <= 3U;
    if (ok) {
        *expected = (size_t)yyjson_get_uint(dim);
        *count = yyjson_arr_size(list);
    }
    for (size_t i = 0; ok && i < *count; ++i) {
        yyjson_val *row = yyjson_arr_get(list, i);
        uint64_t v[4] = {0};
        ok = yyjson_is_arr(row) && yyjson_arr_size(row) == 4U;
        for (size_t j = 0; ok && j < 4U; ++j) {
            yyjson_val *item = yyjson_arr_get(row, j);
            ok = yyjson_is_uint(item);
            if (ok) v[j] = yyjson_get_uint(item);
        }
        ok = ok && v[0] <= VR_EVR_HTTP && v[2] <= VR_EVR_UNQUALIFIED_MAX;
        if (ok) events[i] = (vr_evr_event){(vr_evr_event_kind)v[0], v[1], (vr_evr_body_kind)v[2], v[3]};
    }
    yyjson_doc_free(doc);
    return ok;
}

static bool emit(size_t expected, const vr_evr_result *r) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc), *delays = yyjson_mut_arr(doc), *bits = yyjson_mut_arr(doc);
    yyjson_mut_val *receipt = yyjson_mut_obj(doc);
    bool ok = root && delays && bits && receipt;
    if (ok) {
        yyjson_mut_doc_set_root(doc, root);
        ok = yyjson_mut_obj_add_uint(doc, root, "consumed", r->consumed) &&
             yyjson_mut_obj_add_val(doc, root, "delays", delays) &&
             yyjson_mut_obj_add_uint(doc, root, "http_status", r->succeeded ? 200U : 502U) &&
             yyjson_mut_obj_add_val(doc, root, "receipt", receipt) &&
             yyjson_mut_obj_add_val(doc, root, "vector_bits", bits) &&
             (r->succeeded ? yyjson_mut_obj_add_null(doc, root, "internal_error")
                           : yyjson_mut_obj_add_str(doc, root, "internal_error", r->error));
    }
    if (ok && r->succeeded) {
        ok = yyjson_mut_obj_add_str(doc, receipt, "provider", "fixture-provider") &&
             yyjson_mut_obj_add_str(doc, receipt, "model", "fixture-model") &&
             yyjson_mut_obj_add_uint(doc, receipt, "dimensions", r->vector.count) &&
             yyjson_mut_obj_add_uint(doc, receipt, "expected_dimensions", expected) &&
             yyjson_mut_obj_add_bool(doc, receipt, "ok", r->vector.count == expected);
    } else if (ok) {
        ok = yyjson_mut_obj_add_str(doc, receipt, "detail", "upstream temporarily unavailable");
    }
    for (size_t i = 0; ok && i < r->delay_count; ++i)
        ok = yyjson_mut_arr_append(delays, yyjson_mut_uint(doc, r->delays[i]));
    _Static_assert(sizeof(float) == sizeof(uint32_t), "fixture requires binary32");
    for (size_t i = 0; ok && i < r->vector.count; ++i) {
        uint32_t value;
        memcpy(&value, &r->vector.values[i], sizeof(value));
        ok = yyjson_mut_arr_append(bits, yyjson_mut_uint(doc, value));
    }
    char *wire = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    ok = wire && puts(wire) >= 0;
    free(wire);
    yyjson_mut_doc_free(doc);
    return ok;
}

int main(void) {
    char line[512];
    while (fgets(line, sizeof(line), stdin)) {
        if (!strchr(line, '\n') && !feof(stdin)) return 2;
        size_t expected = 0, count = 0;
        vr_evr_event events[3];
        vr_evr_result result;
        if (!parse(line, &expected, events, &count) ||
            !vr_embedding_virtual_receipts(expected, events, count, &result)) {
            if (puts("HOLD") < 0) return 2;
        } else if (!emit(expected, &result)) {
            return 2;
        }
    }
    return ferror(stdin) ? 2 : 0;
}
