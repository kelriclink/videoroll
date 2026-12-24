#include "videoroll/embedding_virtual_receipts.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define FIXTURE_BODY_CAP (4097U * 6U + 64U)

/* Only fixed JSON specimens; never accept a supplied response body. */
static const char *body_text(const vr_evr_event *event, char buffer[FIXTURE_BODY_CAP]) {
    switch (event->body) {
    case VR_EVR_MALFORMED: return "{";
    case VR_EVR_MISSING: return "{\"data\":[]}";
    case VR_EVR_INVALID: return "{\"data\":[{\"embedding\":[true]}]}";
    case VR_EVR_FIRST_ROW: return "{\"data\":[{\"embedding\":[0.5,-0.25]},{\"embedding\":[true]}]}";
    case VR_EVR_SECOND_ONLY: return "{\"data\":[{}, {\"embedding\":[0.5,-0.25]}]}";
    case VR_EVR_DYADIC:
    case VR_EVR_ZERO: {
        if (event->count > 4097U) return NULL;
        static const char prefix[] = "{\"data\":[{\"embedding\":[";
        static const char suffix[] = "]}]}";
        static const char *const tokens[] = {"0.5", "-0.25", "0", "1.5", "-0.0"};
        size_t used = sizeof(prefix) - 1U;
        memcpy(buffer, prefix, used);
        for (uint64_t i = 0; i < event->count; ++i) {
            if (i) buffer[used++] = ',';
            const char *token = event->body == VR_EVR_ZERO ? "0" : tokens[i % 5U];
            size_t n = strlen(token);
            memcpy(buffer + used, token, n);
            used += n;
        }
        memcpy(buffer + used, suffix, sizeof(suffix));
        return buffer;
    }
    /* Near f32::MAX rounding is not qualified by the existing C parser;
     * deliberately never classify that synthetic marker as a Rust error. */
    case VR_EVR_UNQUALIFIED_MAX:
    case VR_EVR_NO_BODY:
    default: return NULL;
    }
}

bool vr_embedding_virtual_receipts(size_t expected, const vr_evr_event *events,
                                  size_t count, vr_evr_result *out) {
    if (!out) return false;
    *out = (vr_evr_result){0};
    if (expected < 1U || expected > VR_EMBEDDING_VECTOR_MAX_DIMENSIONS ||
        count > 3U || (count && !events)) return false;

    vr_evr_result result = {0};
    for (size_t attempt = 0; attempt < 3U; ++attempt) {
        if (attempt >= count) return false; /* unfinished virtual evidence */
        const vr_evr_event *event = &events[attempt];
        bool retryable = false;
        ++result.consumed;
        if (event->kind == VR_EVR_NON_TIMEOUT || event->kind == VR_EVR_TIMEOUT) {
            (void)snprintf(result.error, sizeof(result.error),
                           "embedding transport failed: %s",
                           event->kind == VR_EVR_TIMEOUT ? "true" : "false");
            retryable = true;
        } else if (event->kind == VR_EVR_HTTP) {
            const uint64_t status = event->status;
            if (status < 100U || status > 999U) return false;
            if (status >= 200U && status <= 299U) {
                char fixture[FIXTURE_BODY_CAP];
                const char *body = body_text(event, fixture);
                if (!body) return false;
                vr_error error;
                if (vr_subtitle_embedding_response(VR_EMBEDDING_OPENAI, expected,
                                                    body, strlen(body), &result.vector, &error)) {
                    result.succeeded = true;
                    result.error[0] = '\0';
                } else {
                    /* Every qualified malformed/missing/invalid/mismatch
                     * specimen terminates immediately, irrespective of earlier errors. */
                    if (error.code != VR_ERROR_UNAVAILABLE) return false;
                    (void)snprintf(result.error, sizeof(result.error), "%s", error.message);
                }
                *out = result;
                return true;
            }
            (void)snprintf(result.error, sizeof(result.error),
                           "embedding endpoint returned HTTP %" PRIu64, status);
            retryable = status == 429U || (status >= 500U && status <= 599U);
        } else {
            return false;
        }
        if (retryable && attempt < 2U) {
            /* Original virtual backoff value, not an instruction to sleep. */
            result.delays[result.delay_count++] = 250U * ((unsigned)attempt + 1U);
            continue;
        }
        *out = result;
        return true;
    }
    return false;
}
