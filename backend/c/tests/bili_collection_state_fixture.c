#include "videoroll/bili_collection_state_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static vr_bili_collection_state_text text(yyjson_val *v) {
    return yyjson_is_str(v) ? (vr_bili_collection_state_text){yyjson_get_str(v), yyjson_get_len(v)} :
                             (vr_bili_collection_state_text){NULL, 0};
}
static bool integer(yyjson_val *v, int64_t *out) {
    if (yyjson_is_sint(v)) { *out = yyjson_get_sint(v); return true; }
    if (yyjson_is_uint(v) && yyjson_get_uint(v) <= INT64_MAX) {
        *out = (int64_t)yyjson_get_uint(v); return true;
    }
    return false;
}
static bool opt_id(yyjson_val *v, vr_bili_collection_state_id *out) {
    if (!v || yyjson_is_null(v)) { *out = (vr_bili_collection_state_id){false,0}; return true; }
    out->present = true;
    return integer(v, &out->value);
}
static bool row_of(yyjson_val *v, vr_bili_collection_state_row *out) {
    int64_t n;
    yyjson_val *reason = yyjson_obj_get(v,"reason");
    if (!integer(yyjson_obj_get(v,"attempts"), &n) || n < 0 || n > UINT32_MAX ||
        !integer(yyjson_obj_get(v,"due_at"), &out->virtual_due_at) ||
        !opt_id(yyjson_obj_get(v,"season_id"), &out->season_id) ||
        !opt_id(yyjson_obj_get(v,"section_id"), &out->section_id) ||
        (reason && !yyjson_is_null(reason) && !yyjson_is_str(reason))) return false;
    out->attempts = (uint32_t)n;
    out->state = text(yyjson_obj_get(v,"state"));
    out->title = text(yyjson_obj_get(v,"title"));
    out->reason = text(reason);
    return out->state.data && out->title.data;
}
static yyjson_mut_val *run(yyjson_mut_doc *doc, yyjson_val *v) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!o) return NULL;
    const char *op = yyjson_get_str(yyjson_obj_get(v,"op")), *detail = NULL;
    char *json = NULL;
    int status = 501;
    vr_bili_collection_state_row r = {0};
    if (!row_of(yyjson_obj_get(v,"row"), &r)) detail = "synthetic typed row outside qualified bounds";
    else if (op && !strcmp(op,"public")) status = vr_bili_collection_state_public(&r,&json,&detail);
    else if (op && !strcmp(op,"observed")) {
        int64_t id;
        if (!integer(yyjson_obj_get(v,"id"),&id)) detail = "synthetic observed id outside i64";
        else status = vr_bili_collection_state_observed(&r,id,text(yyjson_obj_get(v,"title")),&json,&detail);
    } else if (op && !strcmp(op,"defer")) {
        int64_t now;
        if (!integer(yyjson_obj_get(v,"now"),&now)) detail = "synthetic virtual time outside i64";
        else status = vr_bili_collection_state_defer(&r,text(yyjson_obj_get(v,"reason")),now,&json,&detail);
    } else detail = "unknown synthetic collection state operation";
    bool ok = yyjson_mut_obj_add_int(doc,o,"status",status);
    if (detail) ok = ok && yyjson_mut_obj_add_strcpy(doc,o,"detail",detail);
    if (status == 200) {
        yyjson_doc *rj = json ? yyjson_read(json,strlen(json),0) : NULL;
        ok = ok && rj && yyjson_mut_obj_add_val(doc,o,"result",yyjson_val_mut_copy(doc,yyjson_doc_get_root(rj)));
        yyjson_doc_free(rj);
    }
    free(json);
    return ok ? o : NULL;
}
int main(void) {
    const size_t cap = 16U * 1024U * 1024U;
    char *p = malloc(cap+1U);
    if (!p) return 2;
    size_t bytes = fread(p,1,cap+1U,stdin);
    yyjson_doc *in = bytes <= cap ? yyjson_read(p,bytes,0) : NULL;
    free(p);
    if (!in || !yyjson_is_arr(yyjson_doc_get_root(in))) { yyjson_doc_free(in); return 2; }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr = doc ? yyjson_mut_arr(doc) : NULL;
    if (!arr) { yyjson_mut_doc_free(doc); yyjson_doc_free(in); return 2; }
    yyjson_mut_doc_set_root(doc,arr);
    yyjson_val *v; size_t i,n; bool ok = true;
    yyjson_arr_foreach(yyjson_doc_get_root(in),i,n,v) {
        yyjson_mut_val *out = run(doc,v);
        if (!out || !yyjson_mut_arr_append(arr,out)) { ok=false; break; }
    }
    p = ok ? yyjson_mut_write(doc,0,NULL) : NULL;
    yyjson_mut_doc_free(doc); yyjson_doc_free(in);
    if (!p) return 2;
    puts(p); free(p); return 0;
}
