#include "videoroll/subtitle_embedding_vector.h"

#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    vr_embedding_response_kind kind;
    if (strcmp(argv[1], "local") == 0) kind = VR_EMBEDDING_LOCAL;
    else if (strcmp(argv[1], "openai") == 0) kind = VR_EMBEDDING_OPENAI;
    else return 2;
    char *end = NULL;
    unsigned long dim = strtoul(argv[2], &end, 10);
    if (*end != '\0') return 2;
    static char raw[VR_EMBEDDING_RESPONSE_MAX_BYTES + 1U];
    size_t length = fread(raw, 1U, sizeof(raw), stdin);
    if (ferror(stdin)) return 2;
    vr_embedding_vector vector;
    memset(&vector, 0x5a, sizeof(vector));
    vr_error error;
    if (!vr_subtitle_embedding_response(kind, (size_t)dim, raw, length, &vector, &error)) {
        if (vector.count != 0U) return 2;
        for (size_t i = 0U; i < VR_EMBEDDING_VECTOR_MAX_DIMENSIONS; ++i) {
            if (vector.values[i] != 0.0F) return 2;
        }
        puts(error.message);
        return 0;
    }
    if (vector.count != dim) return 2;
    printf("ok %zu", vector.count);
    for (size_t i = 0U; i < vector.count; ++i) {
        uint32_t bits;
        memcpy(&bits, &vector.values[i], sizeof(bits));
        printf(" %08" PRIx32, bits);
    }
    puts("");
    return 0;
}
