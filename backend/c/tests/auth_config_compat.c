#define _POSIX_C_SOURCE 200809L

#include "videoroll/auth.h"
#include "videoroll/config.h"
#include "videoroll/crypto.h"
#include "videoroll/secret_compat.h"

#include <assert.h>
#include <libpq-fe.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void env(const char *name, const char *value) {
    assert((value ? setenv(name, value, 1) : unsetenv(name)) == 0);
}

static void config_compat(void) {
    static const char *const aliases[] = {"psycopg", "psycopg2", "asyncpg"};
    static const char suffix[] = "fixture:p%40ss%3Aword@/vr?host=%2Ftmp%2Fvr&port=5433&sslmode=disable";
    char raw[256], normalized[256];
    vr_config cfg;
    vr_error error;
    env("VIDEOROLL_V2_STORAGE_ROOT", "/tmp/vr-fixture");
    env("VIDEOROLL_V2_INTERNAL_TOKEN", "isolated-synthetic-internal-token-material");
    env("INTERNAL_API_SECRET", "isolated-synthetic-legacy-secret-material");
    env("VIDEOROLL_C_DESKTOP_AUTH_SOCKET", "/tmp/vr-auth/authorizer.sock");
    env("VIDEOROLL_C_DESKTOP_PROXY_UID", "10001");
    env("VIDEOROLL_V2_BIND", NULL);
    env("VIDEOROLL_V2_HTTP_SOCKET", NULL);
    env("VIDEOROLL_C_SAU_DELETE_PROXY_UID", NULL);
    env("VIDEOROLL_V2_STANDALONE", NULL);
    env("VIDEOROLL_V2_SAU_BIND", NULL);
    env("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK", NULL);
    env("VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN", NULL);
    env("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH", NULL);
    env("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX", NULL);
    env("VIDEOROLL_C_SAU_NATIVE_IMPORT", NULL);
    assert(snprintf(normalized, sizeof(normalized), "postgresql://%s", suffix) > 0);
    for (size_t i = 0U; i < sizeof(aliases) / sizeof(aliases[0]); ++i) {
        assert(snprintf(raw, sizeof(raw), "postgresql+%s://%s", aliases[i], suffix) > 0);
        env("DATABASE_URL", raw);
        char *parse_error = NULL;
        assert(PQconninfoParse(raw, &parse_error) == NULL);
        PQfreemem(parse_error);
        assert(vr_config_load(&cfg, &error) && strcmp(cfg.database_url, normalized) == 0);
        PQconninfoOption *parsed = PQconninfoParse(cfg.database_url, NULL);
        assert(parsed != NULL);
        PQconninfoFree(parsed);
        assert(vr_config_load_desktop_authorizer(&cfg, &error));
        assert(strcmp(cfg.database_url, normalized) == 0);
        assert(vr_config_load_sau_readonly(&cfg, &error));
        assert(strcmp(cfg.database_url, normalized) == 0);
        assert(strcmp(getenv("DATABASE_URL"), raw) == 0);
    }
    const char *original[] = {normalized, "postgres://u@localhost/db", "dbname=fixture host=/tmp"};
    for (size_t i = 0U; i < sizeof(original) / sizeof(original[0]); ++i) {
        env("DATABASE_URL", original[i]);
        assert(vr_config_load(&cfg, &error) && strcmp(cfg.database_url, original[i]) == 0);
    }
    env("DATABASE_URL", "");
    assert(!vr_config_load(&cfg, &error) && error.code == VR_ERROR_INVALID_CONFIGURATION);
    env("DATABASE_URL", normalized);
    env("FFMPEG_PATH", "/fixture/fallback");
    env("VIDEOROLL_V2_FFMPEG", NULL);
    assert(vr_config_load(&cfg, &error) && strcmp(cfg.ffmpeg_binary, "/fixture/fallback") == 0);
    env("VIDEOROLL_V2_FFMPEG", "");
    assert(vr_config_load(&cfg, &error) && strcmp(cfg.ffmpeg_binary, "ffmpeg") == 0);
    env("YOUTUBE_COOKIE_FILE", " \xc2\xa0/tmp/fixture with space.txt\xe3\x80\x80\t ");
    assert(vr_config_load(&cfg, &error));
    assert(strcmp(cfg.youtube_cookie_file, "/tmp/fixture with space.txt") == 0);
    env("YOUTUBE_COOKIE_FILE", " \xe2\x80\xaf\t");
    assert(vr_config_load(&cfg, &error) && !cfg.youtube_cookie_file);
    char plain_token[68], padded_token[68];
    assert(vr_auth_internal_service_token(&cfg, plain_token, sizeof(plain_token), &error));
    cfg.legacy_internal_secret = "\xc2\xa0" "isolated-synthetic-legacy-secret-material\xe3\x80\x80";
    assert(vr_auth_internal_service_token(&cfg, padded_token, sizeof(padded_token), &error));
    assert(strcmp(plain_token, padded_token) == 0);
}

static void check_credential(const char *token, const char *expected, vr_error_code code) {
    vr_error error;
    char *plain = NULL;
    size_t length = 0U;
    const bool ok = vr_secret_compat_decode(token, strlen(token), &plain, &length, &error);
    assert(ok == (code == VR_ERROR_NONE) && error.code == code);
    assert(expected ? plain && length == strlen(expected) && strcmp(plain, expected) == 0
                    : plain == NULL && length == 0U);
    vr_secret_compat_free(plain, length);
}

static void fernet_compat(void) {
    /* Synthetic cryptography.fernet fixtures; the first is also used by Rust. */
    static const char token[] = "gAAAAABlU_EAy1UxRatoJvOMAi1rpJc_h_DAnSSCPvaZpWqr2n36yL43lvUN79_66X-rrPZWEz5T_IKSgm_pPqpJc8GNnyVr-tNBw-JlQGPAS1xe5IpbSA4=";
    static const char empty[] = "gAAAAABlU_EA2dusjCGX70cvdHuc3kJXNruHCNfWP7KMbJORMSwr_l_dE-BUuKFYgdkDVqBqHctkH5Ma7xIU7y7N1dS-WLXp4g==";
    char dir[] = "/tmp/vr-auth-test-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char key_path[128], symlink_path[128];
    assert(snprintf(key_path, sizeof(key_path), "%s/key", dir) > 0);
    assert(snprintf(symlink_path, sizeof(symlink_path), "%s/link", dir) > 0);
    FILE *key = fopen(key_path, "wx");
    assert(key != NULL && chmod(key_path, 0600) == 0);
    assert(fputs("KioqKioqKioqKioqKioqKioqKioqKioqKioqKioqKio=\n", key) >= 0 && fclose(key) == 0);
    env("VIDEOROLL_FERNET_KEY_PATH", key_path);
    check_credential(token, "fixture secret\nmultiline", VR_ERROR_NONE);
    check_credential(empty, NULL, VR_ERROR_NONE);
    char unpadded[sizeof(token)];
    memcpy(unpadded, token, sizeof(token));
    unpadded[sizeof(token) - 2U] = '\0';
    check_credential(unpadded, "fixture secret\nmultiline", VR_ERROR_NONE);
    assert(chmod(key_path, 0644) == 0);
    check_credential(token, NULL, VR_ERROR_UNAVAILABLE);
    assert(chmod(key_path, 0600) == 0 && symlink(key_path, symlink_path) == 0);
    env("VIDEOROLL_FERNET_KEY_PATH", symlink_path);
    check_credential(token, NULL, VR_ERROR_UNAVAILABLE);
    assert(unlink(symlink_path) == 0 && unlink(key_path) == 0 && rmdir(dir) == 0);
    check_credential(" \xc2\xa0" "dbplain:v1:fixture\xe3\x80\x80", "fixture", VR_ERROR_NONE);
    check_credential("legacy plaintext", "legacy plaintext", VR_ERROR_NONE);
}

static void admin_cookie_compat(void) {
    static const char prefix[] = "videoroll_admin_device=fixture-cookie.";
    static const char mac[] = ".kRKIaSLQKxpCJhvN13TYJLkoOjQ1eUr5nCZNsNYzVzo";
    const char *expires[] = {"4102444800", "+04102444800", " 4102444800", "1"};
    for (size_t i = 0U; i < sizeof(expires) / sizeof(expires[0]); ++i) {
        char cookie[128];
        assert(snprintf(cookie, sizeof(cookie), "%s%s%s", prefix, expires[i], mac) > 0);
        assert(vr_auth_admin_cookie_valid("fixture-auth-secret-long-enough", "fixture-password-hash", cookie) == (i < 2U));
    }
}

int main(void) {
    (void)umask(0077);
    config_compat();
    fernet_compat();
    admin_cookie_compat();
    puts("auth/config runtime compatibility: ok");
    return 0;
}
