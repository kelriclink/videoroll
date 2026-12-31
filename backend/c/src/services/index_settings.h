#ifndef VR_INDEX_SETTINGS_H
#define VR_INDEX_SETTINGS_H

#include <math.h>
#include <stdint.h>
#include <yyjson.h>

/* The settings API accepts fractional seconds; the transport uses whole
 * seconds. Round up so a request cannot time out earlier than configured. */
static inline uint64_t vr_index_seconds(double seconds) {
    if (!isfinite(seconds)) return 120;
    return seconds < 15 ? 15 : seconds > 300 ? 300 : (uint64_t)ceil(seconds);
}

static inline uint64_t vr_index_timeout(yyjson_val *settings) {
    yyjson_val *v = yyjson_obj_get(settings, "index_timeout_seconds");
    return yyjson_is_num(v) ? vr_index_seconds(yyjson_get_num(v)) : 120;
}

static inline uint64_t vr_index_max_tokens(yyjson_val *settings) {
    yyjson_val *v = yyjson_obj_get(settings, "index_max_tokens");
    uint64_t n = yyjson_is_uint(v) ? yyjson_get_uint(v) : 4096;
    return n < 128 ? 128 : n > 16384 ? 16384 : n;
}

#endif
