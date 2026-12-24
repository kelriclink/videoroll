#include "videoroll/bili_subtitle_receipt_plan.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static vr_bili_subtitle_receipt_text text(yyjson_val *v) {
    return yyjson_is_str(v) ? (vr_bili_subtitle_receipt_text){yyjson_get_str(v), yyjson_get_len(v)}
                           : (vr_bili_subtitle_receipt_text){NULL, 0};
}
static bool integer(yyjson_val *v, int64_t *out) {
    if (yyjson_is_sint(v)) { *out = yyjson_get_sint(v); return true; }
    if (yyjson_is_uint(v) && yyjson_get_uint(v) <= INT64_MAX) {
        *out = (int64_t)yyjson_get_uint(v); return true;
    }
    return false;
}
static bool part_num(yyjson_val *v, size_t *out) {
    uint64_t n;
    if (yyjson_is_uint(v)) n = yyjson_get_uint(v);
    else if (yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) n = (uint64_t)yyjson_get_sint(v);
    else return false;
    if (n > SIZE_MAX) return false;
    *out = (size_t)n;
    return true;
}
static yyjson_mut_val *run(yyjson_mut_doc *doc, yyjson_val *v) {
    yyjson_mut_val *o = yyjson_mut_obj(doc), *result = NULL;
    if (!o) return NULL;
    const char *op = yyjson_get_str(yyjson_obj_get(v, "op")), *detail = NULL;
    int status = 501;
    if (op && !strcmp(op, "receipt")) {
        int64_t cid; size_t part;
        if (!integer(yyjson_obj_get(v, "cid"), &cid) || !part_num(yyjson_obj_get(v, "part"), &part)) {
            detail = "synthetic part or CID outside qualified bounds";
        } else {
            const char *decision = NULL;
            status = vr_bili_subtitle_receipt_diagnose(text(yyjson_obj_get(v, "raw")), part, cid,
                text(yyjson_obj_get(v, "lang")), text(yyjson_obj_get(v, "track")),
                text(yyjson_obj_get(v, "legacy")), &decision, &detail);
            if (status == 200) result = yyjson_mut_strcpy(doc, decision);
        }
    } else if (op && !strcmp(op, "timeline")) {
        char *out = NULL; size_t n = 0;
        status = vr_bili_subtitle_timeline_marker(text(yyjson_obj_get(v, "source")), &out, &n, &detail);
        if (status == 200) result = out ? yyjson_mut_strncpy(doc, out, n) : yyjson_mut_null(doc);
        free(out);
    } else if (op && !strcmp(op, "retry")) {
        int64_t attempts;
        if (!integer(yyjson_obj_get(v, "attempts"), &attempts) ||
            attempts < INT32_MIN || attempts > INT32_MAX) {
            detail = "synthetic attempts outside i32";
        } else {
            bool exhausted = false;
            int64_t seconds = vr_bili_subtitle_retry_seconds((int32_t)attempts, &exhausted);
            result = yyjson_mut_obj(doc);
            if (!result || !yyjson_mut_obj_add_int(doc, result, "seconds", seconds) ||
                !yyjson_mut_obj_add_bool(doc, result, "exhausted", exhausted)) return NULL;
            status = 200;
        }
    } else detail = "unknown synthetic operation";
    if (!yyjson_mut_obj_add_int(doc, o, "status", status)) return NULL;
    if (detail && !yyjson_mut_obj_add_strcpy(doc, o, "detail", detail)) return NULL;
    if (status == 200 && (!result || !yyjson_mut_obj_add_val(doc, o, "result", result))) return NULL;
    return o;
}
int main(void) {
    const size_t cap = 16U * 1024U * 1024U;
    char *p = malloc(cap + 1U);
    if (!p) return 2;
    size_t bytes = fread(p, 1, cap + 1U, stdin);
    yyjson_doc *in = bytes <= cap ? yyjson_read(p, bytes, 0) : NULL;
    free(p);
    if (!in || !yyjson_is_arr(yyjson_doc_get_root(in))) { yyjson_doc_free(in); return 2; }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr = doc ? yyjson_mut_arr(doc) : NULL;
    if (!arr) { yyjson_mut_doc_free(doc); yyjson_doc_free(in); return 2; }
    yyjson_mut_doc_set_root(doc, arr);
    yyjson_val *v; size_t i, n; bool ok = true;
    yyjson_arr_foreach(yyjson_doc_get_root(in), i, n, v) {
        yyjson_mut_val *out = run(doc, v);
        if (!out || !yyjson_mut_arr_append(arr, out)) { ok = false; break; }
    }
    p = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(in);
    if (!p) return 2;
    puts(p); free(p); return 0;
}
