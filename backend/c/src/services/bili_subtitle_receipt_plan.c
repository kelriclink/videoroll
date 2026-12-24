#include "videoroll/bili_subtitle_receipt_plan.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define INPUT_MAX (2U * 1024U * 1024U)
#define TEXT_MAX 65536U

static bool valid_text(vr_bili_subtitle_receipt_text t) {
    if (!t.data || t.length > TEXT_MAX) return false;
    for (int32_t i = 0; i < (int32_t)t.length;) {
        UChar32 cp;
        U8_NEXT((const uint8_t *)t.data, i, (int32_t)t.length, cp);
        if (cp < 0) return false;
    }
    return true;
}

static bool equal(vr_bili_subtitle_receipt_text t, const char *s) {
    size_t n = strlen(s);
    return t.length == n && !memcmp(t.data, s, n);
}

/* Receipt values are opaque; only object key presence is observed, so
 * duplicate keys need no normalization. Bound nesting to the Rust Value
 * depth family; yyjson's strict parser rejects invalid JSON/UTF-8/numbers. */
static bool qualified_value(yyjson_val *v, unsigned depth) {
    if (yyjson_is_obj(v)) {
        if (depth >= 127U) return false;
        yyjson_val *key, *item; size_t i, n;
        yyjson_obj_foreach(v, i, n, key, item) {
            (void)key;
            if (!qualified_value(item, depth + 1U)) return false;
        }
    } else if (yyjson_is_arr(v)) {
        if (depth >= 127U) return false;
        yyjson_val *item; size_t i, n;
        yyjson_arr_foreach(v, i, n, item) {
            if (!qualified_value(item, depth + 1U)) return false;
        }
    }
    return true;
}

static int fail(const char **detail, int status, const char *message) {
    *detail = message;
    return status;
}

int vr_bili_subtitle_receipt_diagnose(vr_bili_subtitle_receipt_text submitted,
    size_t part, int64_t cid, vr_bili_subtitle_receipt_text lang,
    vr_bili_subtitle_receipt_text track_marker, vr_bili_subtitle_receipt_text legacy_marker,
    const char **decision, const char **detail) {
    if (!decision || !detail) return 500;
    *decision = NULL;
    *detail = NULL;
    if (!valid_text(lang) || (!equal(lang, "zh") && !equal(lang, "en")) ||
        !valid_text(track_marker) || !valid_text(legacy_marker))
        return fail(detail, 501, "synthetic subtitle receipt marker outside qualified bounds");
    if (!submitted.data || !submitted.length || submitted.length > INPUT_MAX)
        return fail(detail, 501, "synthetic submitted Value outside qualified bounds");
    yyjson_doc *doc = yyjson_read(submitted.data, submitted.length, 0);
    if (!doc || !qualified_value(yyjson_doc_get_root(doc), 0)) {
        yyjson_doc_free(doc);
        return fail(detail, 501, "synthetic submitted Value outside qualified bounds");
    }
    /* Rust skips English on P2+ before reading any receipt key. The input
     * envelope above is already a parsed Value at the original boundary. */
    if (part > 0U && equal(lang, "en")) {
        *decision = "skip_p2_english";
        yyjson_doc_free(doc);
        return 200;
    }
    char prefix[32];
    int written = snprintf(prefix, sizeof(prefix), "%" PRId64 ":%s:", cid,
                           equal(lang, "zh") ? "zh" : "en");
    if (written < 0 || (size_t)written >= sizeof(prefix)) {
        yyjson_doc_free(doc);
        return fail(detail, 500, "synthetic subtitle receipt diagnostic unavailable");
    }
    size_t plen = (size_t)written;
    size_t cap = plen + (track_marker.length > legacy_marker.length ?
                         track_marker.length : legacy_marker.length);
    char *key = malloc(cap + 1U);
    if (!key) {
        yyjson_doc_free(doc);
        return fail(detail, 500, "synthetic subtitle receipt diagnostic unavailable");
    }
    memcpy(key, prefix, plen);
    yyjson_val *root = yyjson_doc_get_root(doc);
    memcpy(key + plen, track_marker.data, track_marker.length);
    int status = 200;
    if (yyjson_obj_getn(root, key, plen + track_marker.length)) {
        *decision = "skip_completed";
        goto done;
    }
    if (equal(lang, "zh")) {
        memcpy(key + plen, legacy_marker.data, legacy_marker.length);
        if (yyjson_obj_getn(root, key, plen + legacy_marker.length)) {
            *decision = "skip_legacy_chinese";
            goto done;
        }
    }
    if (yyjson_is_obj(root)) {
        yyjson_val *k, *item; size_t i, n;
        yyjson_obj_foreach(root, i, n, k, item) {
            (void)item;
            if (yyjson_get_len(k) >= plen && !memcmp(yyjson_get_str(k), prefix, plen)) {
                status = fail(detail, 409, "native track content changed after submission; manual review required");
                goto done;
            }
        }
    }
    /* This means no prior receipt found in one synthetic Value only. */
    *decision = "no_prior_receipt";
done:
    free(key);
    yyjson_doc_free(doc);
    return status;
}

int vr_bili_subtitle_timeline_marker(vr_bili_subtitle_receipt_text source,
    char **result, size_t *length, const char **detail) {
    static const char from[] = "/subtitle.srt", to[] = "/segments.json";
    if (!result || !length || !detail) return 500;
    *result = NULL;
    *length = 0;
    *detail = NULL;
    if (!valid_text(source))
        return fail(detail, 501, "synthetic timeline marker outside qualified bounds");
    size_t from_len = sizeof(from) - 1U;
    if (source.length < from_len || memcmp(source.data + source.length - from_len, from, from_len))
        return 200;
    size_t prefix_len = source.length - from_len;
    size_t n = prefix_len + sizeof(to) - 1U;
    char *out = malloc(n + 1U);
    if (!out) return fail(detail, 500, "synthetic timeline marker diagnostic unavailable");
    memcpy(out, source.data, prefix_len);
    memcpy(out + prefix_len, to, sizeof(to));
    *result = out;
    *length = n;
    return 200;
}

int64_t vr_bili_subtitle_retry_seconds(int32_t attempts, bool *exhausted) {
    /* Clamp without overflow, equivalent to saturated subtraction then clamp. */
    unsigned shift = attempts <= 1 ? 0U : attempts >= 6 ? 5U : (unsigned)(attempts - 1);
    int64_t seconds = INT64_C(60) * (INT64_C(1) << shift);
    if (exhausted) *exhausted = attempts >= 8;
    return seconds > 1800 ? 1800 : seconds;
}
