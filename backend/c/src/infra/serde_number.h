#ifndef VR_SERDE_NUMBER_H
#define VR_SERDE_NUMBER_H

#include <yyjson.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Input is a validated YYJSON_READ_NUMBER_AS_RAW token. Match serde_json
 * without float_roundtrip: accumulate a u64, discard excess digits, then
 * scale the rounded binary64 significand by a rounded decimal power. */
static inline bool vr_serde_parse_number(yyjson_val *value) {
    const char *p = yyjson_get_raw(value);
    if (!p || yyjson_get_len(value) > INT32_MAX) return false;
    const char *end = p + yyjson_get_len(value);
    bool negative = *p == '-';
    if (negative) ++p;
    bool fraction = false, full = false;
    uint64_t mantissa = 0;
    int64_t scale = 0;
    for (; p < end && *p != 'e' && *p != 'E'; ++p) {
        if (*p == '.') { fraction = true; continue; }
        unsigned digit = (unsigned)(*p - '0');
        if (full || mantissa > (UINT64_MAX - digit) / 10U) {
            full = true;
            if (!fraction) ++scale;
        } else {
            mantissa = mantissa * 10U + digit;
            if (fraction) --scale;
        }
    }
    if (p == end && !fraction && !full) {
        if (!negative) return yyjson_set_uint(value, mantissa);
        if (mantissa == (UINT64_C(1) << 63)) return yyjson_set_sint(value, INT64_MIN);
        if (mantissa && mantissa <= INT64_MAX) return yyjson_set_sint(value, -(int64_t)mantissa);
    }
    if (p < end) {
        ++p;
        bool minus = *p == '-';
        if (minus || *p == '+') ++p;
        int64_t exponent = 0;
        for (; p < end && exponent <= INT32_MAX; ++p) exponent = exponent * 10 + (*p - '0');
        scale += minus ? -exponent : exponent;
    }
    double number = (double)mantissa;
    if (number != 0.0 && scale != 0) {
        if (scale > 308) return false;
        while (scale < -308 && number != 0.0) {
            number /= 1e308;
            scale += 308;
        }
        if (number != 0.0) {
            /* Locale independent and correctly rounded, unlike repeated
             * multiplication or a platform-specific libm pow(). */
            char power[16];
            yyjson_val factor;
            int digits = snprintf(power, sizeof(power), "1e%d", (int)(scale < 0 ? -scale : scale));
            if (digits <= 0 || (size_t)digits >= sizeof(power) ||
                yyjson_read_number(power, &factor, 0, NULL, NULL) != power + digits) return false;
            double divisor = yyjson_get_num(&factor);
            number = scale < 0 ? number / divisor : number * divisor;
        }
    }
    return isfinite(number) && yyjson_set_real(value, negative ? -number : number);
}

/* Preserve the shortest significand, using zmij's decimal exponent window
 * [-5, 15], explicit positive exponent sign and integral float suffix. */
static inline size_t vr_serde_write_number(const yyjson_val *value, char output[64]) {
    char rendered[64], digits[64];
    char *end = yyjson_write_number(value, rendered);
    if (!end) return 0;
    if (!yyjson_is_real(value)) {
        size_t length = (size_t)(end - rendered);
        memcpy(output, rendered, length);
        return length;
    }
    const char *p = rendered;
    char *out = output;
    if (*p == '-') { *out++ = '-'; ++p; }
    size_t count = 0;
    int point = 0;
    bool fraction = false;
    for (; *p && *p != 'e'; ++p) {
        if (*p == '.') { fraction = true; continue; }
        if (*p < '0' || *p > '9' || count == sizeof(digits)) return 0;
        digits[count++] = *p;
        if (!fraction) ++point;
    }
    if (*p == 'e') point += (int)strtol(p + 1, NULL, 10);
    size_t first = 0;
    while (first < count && digits[first] == '0') ++first;
    if (first == count) {
        memcpy(out, "0.0", 3U);
        return (size_t)(out - output) + 3U;
    }
    while (digits[count - 1U] == '0') --count;
    point -= (int)first;
    size_t length = count - first;
    if (length > 17U) return 0;
    const char *sig = digits + first;
    if (point < -4 || point > 16) {
        *out++ = *sig;
        if (length > 1U) {
            *out++ = '.';
            memcpy(out, sig + 1, length - 1U);
            out += length - 1U;
        }
        int n = snprintf(out, 16U, "e%+d", point - 1);
        return n > 0 && n < 16 ? (size_t)(out - output) + (size_t)n : 0U;
    }
    if (point <= 0) {
        *out++ = '0'; *out++ = '.';
        while (point++ < 0) *out++ = '0';
        memcpy(out, sig, length);
        out += length;
    } else {
        size_t whole = (size_t)point;
        for (size_t i = 0; i < whole; ++i) *out++ = i < length ? sig[i] : '0';
        *out++ = '.';
        if (whole >= length) *out++ = '0';
        else { memcpy(out, sig + whole, length - whole); out += length - whole; }
    }
    return (size_t)(out - output);
}
#endif
