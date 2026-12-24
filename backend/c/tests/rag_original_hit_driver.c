#define _POSIX_C_SOURCE 200809L
#include "videoroll/rag_original_hit_fixture.h"
#include "yyjson.h"

#include <float.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROWS_MAX 64U
_Static_assert(sizeof(double) == sizeof(uint64_t) && DBL_MANT_DIG == 53 &&
               DBL_MAX_EXP == 1024, "fixture requires binary64");

static vr_rag_original_span span(yyjson_val *v) {
    return yyjson_is_str(v) ? (vr_rag_original_span){yyjson_get_str(v), yyjson_get_len(v)}
                            : (vr_rag_original_span){0};
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool uuid_parse(vr_rag_original_span s, unsigned char out[16]) {
    if (!s.data || s.length != 36U) return false;
    size_t at = 0U;
    for (size_t i = 0; i < 16U; ++i) {
        if (i == 4U || i == 6U || i == 8U || i == 10U) {
            if (s.data[at++] != '-') return false;
        }
        int a = hex_digit(s.data[at++]), b = hex_digit(s.data[at++]);
        if (a < 0 || b < 0) return false;
        out[i] = (unsigned char)(a * 16 + b);
    }
    return true;
}

static void uuid_text(const unsigned char id[16], char out[37]) {
    static const char hex[] = "0123456789abcdef";
    size_t at = 0U;
    for (size_t i = 0; i < 16U; ++i) {
        if (i == 4U || i == 6U || i == 8U || i == 10U) out[at++] = '-';
        out[at++] = hex[id[i] >> 4U];
        out[at++] = hex[id[i] & 15U];
    }
    out[at] = '\0';
}

/* The source is a typed SQL f64, not a JSON decimal parser. Transport exact
 * bits in the synthetic fixture to test sign and subnormal preservation. */
static bool score_parse(vr_rag_original_span s, double *out) {
    if (!s.data || s.length != 16U) return false;
    uint64_t bits = 0U;
    for (size_t i = 0; i < s.length; ++i) {
        int x = hex_digit(s.data[i]);
        if (x < 0) return false;
        bits = (bits << 4U) | (uint64_t)x;
    }
    memcpy(out, &bits, sizeof(bits));
    return true;
}

static bool row_from_value(yyjson_val *v, vr_rag_original_row *row) {
    if (!yyjson_is_obj(v) ||
        !uuid_parse(span(yyjson_obj_get(v, "id")), row->id) ||
        !score_parse(span(yyjson_obj_get(v, "score_bits")), &row->score)) return false;
    row->item_type = span(yyjson_obj_get(v, "item_type"));
    row->term = span(yyjson_obj_get(v, "term"));
    row->translation = span(yyjson_obj_get(v, "translation"));
    row->title = span(yyjson_obj_get(v, "title"));
    row->content = span(yyjson_obj_get(v, "content"));
    row->description = span(yyjson_obj_get(v, "description"));
    row->domain = span(yyjson_obj_get(v, "domain"));
    return true;
}

static bool add_span(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                     const char *name, vr_rag_original_span s) {
    return yyjson_mut_obj_add_val(doc, obj, name, yyjson_mut_strncpy(doc, s.data, s.length));
}

static bool add_hit(yyjson_mut_doc *doc, yyjson_mut_val *array,
                    const vr_rag_original_hit *hit, bool reviewed) {
    char id[37], bits[17];
    uuid_text(hit->id, id);
    uint64_t value = 0U;
    memcpy(&value, &hit->score, sizeof(value));
    if (snprintf(bits, sizeof(bits), "%016" PRIx64, value) != 16) return false;

    yyjson_mut_val *entry = yyjson_mut_obj(doc), *obj = yyjson_mut_obj(doc);
    return entry && obj &&
        yyjson_mut_obj_add_strcpy(doc, obj, "id", id) &&
        add_span(doc, obj, "kind", hit->kind) &&
        add_span(doc, obj, "title", hit->title) &&
        add_span(doc, obj, "source_ref", hit->source_ref) &&
        add_span(doc, obj, "content", hit->content) &&
        yyjson_mut_obj_add_real(doc, obj, "score", hit->score) &&
        add_span(doc, obj, "scope", hit->scope) &&
        yyjson_mut_obj_add_val(doc, entry, "hit", obj) &&
        yyjson_mut_obj_add_strcpy(doc, entry, "score_bits", bits) &&
        (!reviewed || add_span(doc, entry, "key", hit->key)) &&
        yyjson_mut_arr_append(array, entry);
}

static bool run(yyjson_mut_doc *doc, yyjson_mut_val *obj, yyjson_val *input) {
    if (!yyjson_is_obj(input)) return false;
    yyjson_val *norm = yyjson_obj_get(input, "normalize");
    if (norm) {
        char *output = NULL;
        size_t length = 0U;
        bool ok = vr_rag_original_normalize(span(norm), &output, &length) &&
                  add_span(doc, obj, "key", (vr_rag_original_span){output, length});
        free(output);
        return ok;
    }

    yyjson_val *rv = yyjson_obj_get(input, "reviewed"), *rows = yyjson_obj_get(input, "rows");
    if (!yyjson_is_bool(rv) || !yyjson_is_arr(rows) ||
        yyjson_arr_size(rows) > ROWS_MAX) return false;
    bool reviewed = yyjson_get_bool(rv);
    yyjson_mut_val *array = yyjson_mut_obj_add_arr(doc, obj, "hits");
    if (!array) return false;
    for (size_t i = 0; i < yyjson_arr_size(rows); ++i) {
        vr_rag_original_row row = {0};
        vr_rag_original_hit hit = {0};
        bool ok = row_from_value(yyjson_arr_get(rows, i), &row) &&
                  vr_rag_original_project(&row, reviewed, &hit) &&
                  add_hit(doc, array, &hit, reviewed);
        vr_rag_original_hit_clear(&hit);
        if (!ok) return false;
    }
    return true;
}

int main(void) {
    char *line = NULL;
    size_t cap = 0U;
    ssize_t n;
    int rc = 0;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        if (n > 8LL * 1024LL * 1024LL) { rc = 2; break; }
        yyjson_doc *input = yyjson_read(line, (size_t)n, 0);
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *obj = doc ? yyjson_mut_obj(doc) : NULL;
        bool ok = obj && run(doc, obj, input ? yyjson_doc_get_root(input) : NULL);
        if (ok) ok = yyjson_mut_obj_add_bool(doc, obj, "ok", true);
        if (!ok) {
            /* Never return partial output of an unqualified batch. */
            yyjson_mut_doc_free(doc);
            doc = yyjson_mut_doc_new(NULL);
            obj = doc ? yyjson_mut_obj(doc) : NULL;
            if (!obj || !yyjson_mut_obj_add_bool(doc, obj, "ok", false)) rc = 2;
        }
        if (!rc) yyjson_mut_doc_set_root(doc, obj);
        char *response = rc ? NULL : yyjson_mut_write(doc, 0, NULL);
        if (response) puts(response); else rc = 2;
        free(response);
        yyjson_mut_doc_free(doc);
        yyjson_doc_free(input);
        if (rc) break;
    }
    free(line);
    return rc;
}
