#include "videoroll/bili_collection_state_fixture.h"

#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define TEXT_MAX 65536U
#define LITERAL(s) ((vr_bili_collection_state_text){(s), sizeof(s)-1U})

static bool valid_text(vr_bili_collection_state_text t) {
    if (!t.data || t.length > TEXT_MAX) return false;
    for (int32_t i = 0; i < (int32_t)t.length;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)t.data, i, (int32_t)t.length, cp);
        if (cp < 0) return false;
    }
    return true;
}
static bool equal(vr_bili_collection_state_text a, vr_bili_collection_state_text b) {
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static bool valid_row(const vr_bili_collection_state_row *r) {
    return r && valid_text(r->state) && valid_text(r->title) &&
        (r->reason.data ? valid_text(r->reason) : r->reason.length == 0);
}
static int fail(const char **detail, int status, const char *message) {
    *detail = message;
    return status;
}
static bool add_id(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                   vr_bili_collection_state_id id) {
    return id.present ? yyjson_mut_obj_add_int(doc, obj, key, id.value) :
                        yyjson_mut_obj_add_null(doc, obj, key);
}
static yyjson_mut_val *public_value(yyjson_mut_doc *doc, const vr_bili_collection_state_row *r) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    bool pending = equal(r->state, LITERAL("pending")) || equal(r->state, LITERAL("creating")) ||
                   equal(r->state, LITERAL("attaching"));
    if (!o ||
        !yyjson_mut_obj_add_bool(doc, o, "ok", equal(r->state, LITERAL("succeeded"))) ||
        !yyjson_mut_obj_add_bool(doc, o, "skipped", equal(r->state, LITERAL("skipped"))) ||
        !yyjson_mut_obj_add_bool(doc, o, "pending", pending) ||
        !yyjson_mut_obj_add_strncpy(doc, o, "state", r->state.data, r->state.length) ||
        !yyjson_mut_obj_add_strncpy(doc, o, "title", r->title.data, r->title.length) ||
        !add_id(doc, o, "season_id", r->season_id) ||
        !add_id(doc, o, "section_id", r->section_id) ||
        !yyjson_mut_obj_add_uint(doc, o, "attempts", r->attempts)) return NULL;
    bool ok = r->reason.data ?
        yyjson_mut_obj_add_strncpy(doc, o, "reason", r->reason.data, r->reason.length) :
        yyjson_mut_obj_add_null(doc, o, "reason");
    return ok ? o : NULL;
}
static int output(const vr_bili_collection_state_row *r, bool virtual_result,
                  char **json, const char **detail) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *public = doc ? public_value(doc, r) : NULL;
    yyjson_mut_val *root = public;
    if (virtual_result && public) {
        root = yyjson_mut_obj(doc);
        if (!root || !yyjson_mut_obj_add_val(doc, root, "public_state", public) ||
            !yyjson_mut_obj_add_int(doc, root, "virtual_due_at", r->virtual_due_at)) root = NULL;
    }
    if (!root) {
        yyjson_mut_doc_free(doc);
        return fail(detail, 500, "synthetic collection state projection unavailable");
    }
    yyjson_mut_doc_set_root(doc, root);
    *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    if (!*json) return fail(detail, 500, "synthetic collection state projection unavailable");
    return 200;
}
int vr_bili_collection_state_public(const vr_bili_collection_state_row *r,
    char **json, const char **detail) {
    if (!json || !detail) return 500;
    *json = NULL; *detail = NULL;
    if (!valid_row(r)) return fail(detail, 501, "synthetic collection state outside qualified bounds");
    return output(r, false, json, detail);
}
int vr_bili_collection_state_observed(const vr_bili_collection_state_row *r,
    int64_t observed_id, vr_bili_collection_state_text observed_title,
    char **json, const char **detail) {
    if (!json || !detail) return 500;
    *json = NULL; *detail = NULL;
    if (!valid_row(r) || !valid_text(observed_title))
        return fail(detail, 501, "synthetic collection assignment outside qualified bounds");
    /* Copy only the synthetic display row. This represents already-observed
     * Some, not an owner check, archive receipt or permission. */
    vr_bili_collection_state_row local = *r;
    bool matches_identity = !local.season_id.present || local.season_id.value == observed_id;
    local.season_id = (vr_bili_collection_state_id){true, observed_id};
    if (equal(observed_title, local.title) && matches_identity) {
        local.state = LITERAL("succeeded");
        local.reason = (vr_bili_collection_state_text){NULL, 0};
    } else {
        local.state = LITERAL("skipped");
        local.reason = LITERAL("different_collection_already_assigned");
    }
    return output(&local, true, json, detail);
}
int vr_bili_collection_state_defer(const vr_bili_collection_state_row *r,
    vr_bili_collection_state_text reason, int64_t virtual_now,
    char **json, const char **detail) {
    if (!json || !detail) return 500;
    *json = NULL; *detail = NULL;
    if (!valid_row(r) || !valid_text(reason) || virtual_now > INT64_MAX - INT64_C(3600))
        return fail(detail, 501, "synthetic collection defer outside qualified bounds");
    vr_bili_collection_state_row local = *r;
    local.reason = reason;
    if (local.attempts != UINT32_MAX) ++local.attempts;
    if (local.attempts >= 97U)
        local.state = equal(local.state, LITERAL("pending")) ? LITERAL("failed") : LITERAL("unknown");
    local.virtual_due_at = virtual_now + INT64_C(3600);
    return output(&local, true, json, detail);
}
