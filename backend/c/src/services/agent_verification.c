#include "videoroll/agent_verification.h"

#include <math.h>
#include <string.h>
#include <unicode/utf8.h>

static bool uuid_urn_prefix(const char *text) {
    static const char prefix[] = "urn:uuid:";
    for (size_t i = 0U; i < 9U; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
        if (c != (unsigned char)prefix[i]) return false;
    }
    return true;
}

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool vr_agent_uuid_parse(const char *text, size_t length, unsigned char out[16]) {
    if (text == NULL || out == NULL) return false;
    if (length == 38U && text[0] == '{' && text[37] == '}') {
        ++text;
        length = 36U;
    } else if (length == 45U && uuid_urn_prefix(text)) {
        text += 9U;
        length = 36U;
    }
    if (length != 32U && length != 36U) return false;
    unsigned char parsed[16] = {0};
    size_t digit = 0U;
    for (size_t i = 0U; i < length; ++i) {
        if (length == 36U && (i == 8U || i == 13U || i == 18U || i == 23U)) {
            if (text[i] != '-') return false;
            continue;
        }
        int h = hex_digit((unsigned char)text[i]);
        if (h < 0) return false;
        parsed[digit / 2U] |= (unsigned char)((unsigned)h << ((digit % 2U) ? 0U : 4U));
        ++digit;
    }
    memcpy(out, parsed, sizeof(parsed));
    return true;
}

static bool reason_within_limit(const char *text, size_t length) {
    if (length > 4800U) return false; /* At most four UTF-8 bytes per scalar. */
    size_t count = 0U;
    int32_t i = 0;
    while (i < (int32_t)length) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)text, i, (int32_t)length, codepoint);
        if (codepoint < 0 || ++count > 1200U) return false;
    }
    return true;
}

typedef struct {
    unsigned char ids[VR_AGENT_VERIFICATION_MAX_EVIDENCE][16];
} evidence_parse;

static bool parse_evidence(const vr_json_document *raw, vr_json_value item,
                           size_t index, void *context) {
    evidence_parse *data = context;
    const char *text;
    size_t length;
    unsigned char id[16];
    if (!vr_json_value_is_string(raw, item, &text, &length) ||
        !vr_agent_uuid_parse(text, length, id)) return false;
    if (index < VR_AGENT_VERIFICATION_MAX_EVIDENCE) {
        memcpy(data->ids[index], id, sizeof(id));
    }
    return true;
}

static bool decision_document(const vr_json_document *raw,
                              const unsigned char (*allowed)[16], size_t allowed_count,
                              vr_agent_verification *out, vr_error *error) {
    static const char *const keys[] = {
        "supported", "context_consistent", "should_write", "should_auto_approve",
        "confidence", "reason", "evidence_ids"
    };
    vr_json_value values[7] = {0};
    vr_agent_verification v = {0};
    evidence_parse parsed = {0};
    const char *reason;
    if (raw == NULL || !vr_json_root_is_object(raw)) goto invalid;
    vr_json_value root = vr_json_root_value(raw);
    size_t n = vr_json_value_size(raw, root);
    /* The immutable adapter's object ordinal lookup re-walks the object.
     * Cap repeated known fields before scanning malformed model output. */
    if (n > 256U) goto invalid;
    for (size_t i = 0U; i < n; ++i) {
        const char *key;
        size_t length;
        vr_json_value value;
        if (!vr_json_object_entry_at(raw, root, i, &key, &length, &value)) goto invalid;
        size_t k;
        for (k = 0U; k < 7U; ++k) {
            if (strlen(keys[k]) == length && memcmp(key, keys[k], length) == 0) break;
        }
        if (k == 7U) goto invalid;
        /* Original first parses into serde_json::Value; last duplicate wins. */
        values[k] = value;
    }
    if (!vr_json_value_is_bool(raw, values[0], &v.supported) ||
        !vr_json_value_is_bool(raw, values[1], &v.context_consistent) ||
        !vr_json_value_is_bool(raw, values[2], &v.should_write) ||
        !vr_json_value_is_bool(raw, values[3], &v.should_auto_approve) ||
        !vr_json_value_number(raw, values[4], &v.confidence) ||
        !vr_json_value_is_string(raw, values[5], &reason, &v.reason_length) ||
        !vr_json_value_is_array(raw, values[6])) goto invalid;
    size_t count = vr_json_value_size(raw, values[6]);
    /* Deserialize all UUIDs first, even beyond cap, to keep Rust's error class. */
    if (!vr_json_array_visit(raw, values[6], parse_evidence, &parsed)) goto invalid;
    if (!isfinite(v.confidence) || v.confidence < 0.0 || v.confidence > 1.0 ||
        !reason_within_limit(reason, v.reason_length) || count > VR_AGENT_VERIFICATION_MAX_EVIDENCE) goto evidence;
    for (size_t i = 0U; i < count; ++i) {
        bool found = false;
        for (size_t j = 0U; j < allowed_count && !found; ++j) {
            found = memcmp(parsed.ids[i], allowed[j], 16U) == 0;
        }
        if (!found) goto evidence;
        for (size_t j = 0U; j < i; ++j) {
            if (memcmp(parsed.ids[i], parsed.ids[j], 16U) == 0) goto evidence;
        }
    }
    v.evidence_count = count;
    memcpy(v.reason, reason, v.reason_length);
    memcpy(v.evidence_ids, parsed.ids, sizeof(parsed.ids));
    *out = v;
    return true;
invalid:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid knowledge verification response");
    return false;
evidence:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid verification evidence or confidence");
    return false;
}

bool vr_agent_verification_decision(const char *raw, size_t raw_length,
                                    const unsigned char (*allowed)[16], size_t allowed_count,
                                    vr_agent_verification *out, vr_error *error) {
    vr_error_clear(error);
    if (out != NULL) *out = (vr_agent_verification){0};
    if (out == NULL || (allowed_count != 0U && allowed == NULL) ||
        allowed_count > VR_AGENT_VERIFICATION_MAX_EVIDENCE) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid verification arguments");
        return false;
    }
    if (raw_length > VR_AGENT_VERIFICATION_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "verification response exceeds byte budget");
        return false;
    }
    vr_json_document *doc = NULL;
    vr_error parse_error;
    if (!vr_json_parse(raw, raw_length, VR_AGENT_VERIFICATION_MAX_BYTES, &doc, &parse_error)) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "RAG Agent reply is not strict JSON");
        return false;
    }
    bool okay = decision_document(doc, allowed, allowed_count, out, error);
    vr_json_document_free(doc);
    return okay;
}

bool vr_agent_verification_accepted(const vr_agent_verification *decision) {
    return decision != NULL && decision->supported && decision->context_consistent &&
        decision->should_write && decision->confidence >= 0.7 &&
        decision->evidence_count != 0U;
}
