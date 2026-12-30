#define _POSIX_C_SOURCE 200809L
#include "videoroll/publish_all_guard.h"
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    char *line = NULL;
    size_t size = 0;
    ssize_t n;
    while ((n = getline(&line, &size, stdin)) >= 0) {
        char *canonical = NULL, digest[65];
        vr_error error = {0};
        int status = vr_publish_all_decode_draft(line, (size_t)n, &canonical, digest, &error);
        if (status == 200) printf("%s\t%s\n", digest, canonical);
        else printf("%d\n", status);
        free(canonical);
    }
    free(line);
    return ferror(stdin) || ferror(stdout);
}
