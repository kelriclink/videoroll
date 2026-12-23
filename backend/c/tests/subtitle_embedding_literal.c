#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_embedding_vector.h"

#include <fenv.h>
#include <inttypes.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4) return 2;
    const bool rag = strcmp(argv[1], "rag") == 0;
    if (!rag && strcmp(argv[1], "literal") != 0) return 2;
    vr_embedding_vector vector = {0};
    uint32_t bits;
    while (scanf("%8" SCNx32, &bits) == 1) {
        if (vector.count == VR_EMBEDDING_VECTOR_MAX_DIMENSIONS) {
            ++vector.count;
            break;
        }
        memcpy(&vector.values[vector.count++], &bits, sizeof(bits));
    }
    int rounding = FE_TONEAREST;
    if (argc >= 3) {
        if (strcmp(argv[2], "down") == 0) rounding = FE_DOWNWARD;
        else if (strcmp(argv[2], "up") == 0) rounding = FE_UPWARD;
        else if (strcmp(argv[2], "zero") == 0) rounding = FE_TOWARDZERO;
        else if (strcmp(argv[2], "nearest") != 0) return 2;
    }
    if (fesetround(rounding) != 0 || feraiseexcept(FE_INEXACT) != 0) return 2;
    const int flags = fetestexcept(FE_ALL_EXCEPT);
    locale_t selected = (locale_t)0;
    locale_t previous = (locale_t)0;
    if (argc == 4) {
        selected = newlocale(LC_NUMERIC_MASK, argv[3], (locale_t)0);
        if (selected == (locale_t)0) return 2;
        previous = uselocale(selected);
        if (previous == (locale_t)0) return 2;
    }
    locale_t locale_before = uselocale((locale_t)0);
    char *output = NULL;
    vr_error error;
    bool okay = rag ? vr_subtitle_embedding_rag_literal(&vector, &output, &error) :
                      vr_subtitle_embedding_vector_literal(&vector, &output, &error);
    if (fegetround() != rounding || fetestexcept(FE_ALL_EXCEPT) != flags ||
        uselocale((locale_t)0) != locale_before) return 2;
    if (selected != (locale_t)0) {
        if (uselocale(previous) == (locale_t)0) return 2;
        freelocale(selected);
    }
    if (okay) {
        if (output == NULL) return 2;
        puts(output);
    } else {
        if (output != NULL) return 2;
        puts(error.message);
    }
    free(output);
    return 0;
}
