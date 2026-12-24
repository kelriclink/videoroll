/* Debug-only private fixture driver, not an HTTP endpoint. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/v2_workflow_read.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool hex32(const char *s) {
    if (s == NULL || strlen(s) < 32U) return false;
    for (size_t i = 0U; i < 32U; ++i)
        if (strchr("0123456789abcdef", s[i]) == NULL) return false;
    return true;
}
static bool fixture_root(const char *root) {
    static const char prefix[] = "/tmp/vr-v2-workflows-";
    if (root == NULL || strncmp(root, prefix, sizeof(prefix)-1U) != 0) return false;
    const char *tail = root + sizeof(prefix)-1U;
    size_t n = strlen(tail);
    if (n < 8U || n > 32U) return false;
    for (size_t i = 0U; i < n; ++i)
        if (strchr("abcdefghijklmnopqrstuvwxyz0123456789_", tail[i]) == NULL) return false;
    return true;
}
static bool fixture_url(const char *url, const char *root) {
    static const char prefix[] = "postgresql://postgres:", suffix[] = "@localhost/postgres?host=";
    if (url == NULL || strncmp(url, prefix, sizeof(prefix)-1U) != 0) return false;
    const char *p = url + sizeof(prefix)-1U;
    if (!hex32(p) || strncmp(p+32, suffix, sizeof(suffix)-1U) != 0) return false;
    p += 32U + sizeof(suffix)-1U;
    char expected[256]; size_t n = 0U;
    for (size_t i = 0U; root[i] != '\0'; ++i) {
        if (root[i] == '/') {
            if (n+3U >= sizeof(expected)) return false;
            memcpy(expected+n, "%2F", 3U); n += 3U;
        } else {
            if (n+1U >= sizeof(expected)) return false;
            expected[n++] = root[i];
        }
    }
    if (n+6U >= sizeof(expected)) return false;
    memcpy(expected+n, "%2Fpg", 6U);
    return strcmp(p, expected) == 0;
}
int main(int argc, char **argv) {
    const char *root = getenv("VR_V2_WORKFLOW_FIXTURE_ROOT");
    const char *url = getenv("VR_V2_WORKFLOW_FIXTURE_DATABASE_URL");
    const char *marker = getenv("VR_V2_WORKFLOW_FIXTURE_MARKER");
    struct stat st;
    vr_db_pool *db = NULL;
    vr_db_result *guard = NULL;
    vr_error error;
    if (argc != 3 || (strcmp(argv[1], "list") != 0 && strcmp(argv[1], "detail") != 0) || !fixture_root(root) || lstat(root, &st) != 0 ||
        !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077U) != 0U ||
        marker == NULL || strlen(marker) != 32U || !hex32(marker) ||
        !fixture_url(url, root) || !vr_db_pool_open(url, 1U, 3U, &db, &error))
        return 2;
    bool is_fixture = vr_db_query_params(db,
        "SELECT 1 FROM v2_workflow_read_fixture_guard WHERE marker=$1",
        1, (const char *const[]){marker}, &guard, &error) && vr_db_result_rows(guard) == 1U;
    vr_db_result_free(guard);
    if (!is_fixture) { vr_db_pool_close(db); return 2; }
    char *body = NULL;
    size_t n = 0U;
    unsigned int status = vr_v2_workflow_read(db, argv[2], strcmp(argv[1], "detail") == 0, &body, &n, &error);
    if (status == 200U && body != NULL) {
        printf("{\"status\":200,\"body\":");
        (void)fwrite(body, 1U, n, stdout);
        puts("}");
    } else printf("{\"status\":%u,\"body\":null}\n", status);
    free(body);
    vr_db_pool_close(db);
    return 0;
}
