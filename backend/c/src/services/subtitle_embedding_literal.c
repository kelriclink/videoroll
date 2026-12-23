#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_embedding_vector.h"

#include <fenv.h>
#include <float.h>
#include <stdint.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { COMPONENT_BYTES = 32 };
_Static_assert(FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128 &&
               sizeof(float) == sizeof(uint32_t), "embedding requires IEEE binary32");

static bool component(float value, char text[COMPONENT_BYTES], size_t *length) {
    const double f = (double)value;
    if (f == 0.0) {
        memcpy(text, "0", 2U);
        *length = 1U;
        return true;
    }
    const int exponent = (int)floor(log10(fabs(f)));
    int written;
    if (exponent < -4 || exponent >= 8) {
        written = snprintf(text, COMPONENT_BYTES, "%.7e", f);
        if (written < 0 || written >= COMPONENT_BYTES) return false;
        /* Rust scientific formatting keeps seven fractional digits but uses
         * e7/e-7, not libc's e+07/e-07. Normalize only exponent spelling. */
        char *e = strchr(text, 'e');
        if (e == NULL) return false;
        char *digits = e + 1;
        char *out = digits;
        if (*digits == '-') {
            *out++ = *digits++;
        } else if (*digits == '+') {
            ++digits;
        }
        while (*digits == '0' && digits[1] != '\0') ++digits;
        memmove(out, digits, strlen(digits) + 1U);
        *length = strlen(text);
    } else {
        written = snprintf(text, COMPONENT_BYTES, "%.*f", 7 - exponent, f);
        if (written < 0 || written >= COMPONENT_BYTES) return false;
        *length = (size_t)written;
        if (strchr(text, '.') != NULL) {
            while (*length > 0U && text[*length - 1U] == '0') --*length;
            if (*length > 0U && text[*length - 1U] == '.') --*length;
            text[*length] = '\0';
        }
    }
    return true;
}

static bool literal_for(const vr_embedding_vector *vector, bool rag,
                        char **literal, vr_error *error) {
    vr_error_clear(error);
    if (literal != NULL) *literal = NULL;
    if (literal == NULL || vector == NULL || vector->count > VR_EMBEDDING_VECTOR_MAX_DIMENSIONS) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid embedding literal arguments");
        return false;
    }
    bool nonzero = false;
    for (size_t i = 0U; i < vector->count; ++i) {
        /* Inspect binary32 bits before changing fenv: signaling NaN must
         * not trap or set the caller's exception flags. */
        uint32_t bits;
        memcpy(&bits, &vector->values[i], sizeof(bits));
        if ((bits & UINT32_C(0x7f800000)) == UINT32_C(0x7f800000)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "embedding literal requires finite values");
            return false;
        }
        if ((bits & UINT32_C(0x7fffffff)) != 0U) nonzero = true;
    }
    if (rag && !nonzero) {
        vr_error_set(error, VR_ERROR_UNAVAILABLE, "RAG query returned zero vector");
        return false;
    }

    /* POSIX thread-local locale, not setlocale/process-global mutation.
     * Save the caller's floating-point environment, including exception flags
     * and traps; format nearest/ties-to-even like original Rust formatting. */
    locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (numeric == (locale_t)0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "embedding numeric locale unavailable");
        return false;
    }
    locale_t previous = uselocale(numeric);
    if (previous == (locale_t)0) {
        freelocale(numeric);
        vr_error_set(error, VR_ERROR_INTERNAL, "embedding numeric locale unavailable");
        return false;
    }
    fenv_t original_env;
    bool saved_env = feholdexcept(&original_env) == 0;
    bool okay = false;
    char *result = NULL;
    if (!saved_env || fesetround(FE_TONEAREST) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "embedding rounding environment unavailable");
        goto finish;
    }
    /* Dimensions bounded above; each formatted component is < 32 bytes. */
    result = malloc(vector->count * (COMPONENT_BYTES + 1U) + 3U);
    if (result == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "embedding literal allocation failed");
        goto finish;
    }
    size_t used = 0U;
    result[used++] = '[';
    for (size_t i = 0U; i < vector->count; ++i) {
        char text[COMPONENT_BYTES];
        size_t length;
        if (!component(vector->values[i], text, &length)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "embedding component formatting failed");
            goto finish;
        }
        if (i != 0U) result[used++] = ',';
        memcpy(result + used, text, length);
        used += length;
    }
    result[used++] = ']';
    result[used] = '\0';
    okay = true;
finish:
    if (saved_env && fesetenv(&original_env) != 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "embedding rounding environment restore failed");
        okay = false;
    }
    /* Do not free a locale still installed on the thread if restore fails. */
    if (uselocale(previous) == (locale_t)0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "embedding numeric locale restore failed");
        okay = false;
    } else {
        freelocale(numeric);
    }
    if (okay) *literal = result;
    else free(result);
    return okay;
}

bool vr_subtitle_embedding_vector_literal(const vr_embedding_vector *vector,
                                           char **literal, vr_error *error) {
    return literal_for(vector, false, literal, error);
}

bool vr_subtitle_embedding_rag_literal(const vr_embedding_vector *vector,
                                       char **literal, vr_error *error) {
    return literal_for(vector, true, literal, error);
}
