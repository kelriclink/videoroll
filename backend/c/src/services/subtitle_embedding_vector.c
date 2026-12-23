#include "videoroll/subtitle_embedding_vector.h"
#include "videoroll/json.h"

#include <float.h>
#include <math.h>

/* Rust f32 and pgvector use IEEE binary32; avoid an undefined out-of-range
 * C double->float cast for the local branch's rounded maximum. */
_Static_assert(FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "embedding requires IEEE binary32");

typedef struct {
    vr_embedding_response_kind kind;
    size_t expected;
    vr_embedding_vector *vector;
    bool any_nonzero;
} vector_parse;

static bool parse_component(const vr_json_document *doc, vr_json_value item,
                            size_t index, void *context) {
    vector_parse *parse = context;
    double number;
    if (!vr_json_value_number(doc, item, &number) || !isfinite(number)) return false;
    /* serde_json's default decimal parser and yyjson may round a raw token
     * at FLT_MAX to opposite sides of the boundary. Fail closed at exactly
     * max for the remote branch; never accept an ambiguous upper limit. */
    if (parse->kind == VR_EMBEDDING_OPENAI && fabs(number) >= (double)FLT_MAX) return false;
    float narrowed;
    if (fabs(number) > (double)FLT_MAX) {
        /* Local Rust casts first; a small interval above FLT_MAX still rounds
         * to finite max (nearest, ties-to-even). At overflow midpoint rounds
         * to infinity. The remote branch already rejected this range. */
        if (fabs(number) >= 0x1.ffffffp127) return false;
        narrowed = number < 0.0 ? -FLT_MAX : FLT_MAX;
    } else {
        narrowed = (float)number;
    }
    if (!isfinite(narrowed)) return false;
    if (index < parse->expected) parse->vector->values[index] = narrowed;
    if (narrowed != 0.0F) parse->any_nonzero = true;
    return true;
}

bool vr_subtitle_embedding_response(vr_embedding_response_kind kind,
                                     size_t expected_dimensions,
                                     const char *json, size_t json_length,
                                     vr_embedding_vector *out, vr_error *error) {
    vr_error_clear(error);
    if (out != NULL) *out = (vr_embedding_vector){0};
    if (out == NULL || expected_dimensions < 1U ||
        expected_dimensions > VR_EMBEDDING_VECTOR_MAX_DIMENSIONS ||
        (kind != VR_EMBEDDING_LOCAL && kind != VR_EMBEDDING_OPENAI)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid embedding response arguments");
        return false;
    }
    if (json_length > VR_EMBEDDING_RESPONSE_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "embedding response exceeds byte budget");
        return false;
    }
    vr_json_document *doc = NULL;
    vr_error parse_error;
    if (!vr_json_parse(json, json_length, VR_EMBEDDING_RESPONSE_MAX_BYTES, &doc, &parse_error)) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "%s", kind == VR_EMBEDDING_LOCAL ?
                     "local embedding response malformed JSON" : "embedding endpoint returned malformed JSON");
        return false;
    }
    vr_json_value root = vr_json_root_value(doc);
    vr_json_value raw;
    if (kind == VR_EMBEDDING_LOCAL) {
        raw = vr_json_object_get_last_value(doc, root, "embedding");
    } else {
        vr_json_value rows = vr_json_object_get_last_value(doc, root, "data");
        vr_json_value first = vr_json_array_get_value(doc, rows, 0U);
        raw = vr_json_object_get_last_value(doc, first, "embedding");
    }
    bool okay = false;
    if (!vr_json_value_is_array(doc, raw)) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "%s", kind == VR_EMBEDDING_LOCAL ?
                     "local embedding response missing vector" : "embedding response missing data[0].embedding");
    } else {
        vector_parse parse = {kind, expected_dimensions, out, false};
        size_t count = vr_json_value_size(doc, raw);
        /* Rust deserializes all components before checking count/zero.
         * Traverse even overlong vector but never allocate or copy extra
         * slots, and stop as soon as malformed element is discovered. */
        if (!vr_json_array_visit(doc, raw, parse_component, &parse)) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE, "%s", kind == VR_EMBEDDING_LOCAL ?
                         "invalid embedding values" : "embedding vector contains invalid values");
        } else if (count != expected_dimensions ||
                   (kind == VR_EMBEDDING_LOCAL && !parse.any_nonzero)) {
            vr_error_set(error, VR_ERROR_UNAVAILABLE,
                         kind == VR_EMBEDDING_LOCAL ?
                         "local embedding dimension mismatch/empty vector: expected %zu, got %zu" :
                         "embedding dimension mismatch: expected %zu, got %zu",
                         expected_dimensions, count);
        } else {
            out->count = count;
            okay = true;
        }
    }
    vr_json_document_free(doc);
    if (!okay) *out = (vr_embedding_vector){0};
    return okay;
}
