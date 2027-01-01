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

static void config_path_defaults(void) {
    char executable[VR_CONFIG_EXECUTABLE_PATH_CAPACITY];
    vr_error error;
    assert(strcmp(vr_config_sau_runtime_dir(), "/opt/social-auto-upload-rust") == 0);
    assert(strcmp(vr_config_sau_cookies_dir(), "/opt/social-auto-upload-rust/cookies") == 0);
    assert(strcmp(vr_config_systemctl_path(), "/usr/bin/systemctl") == 0);
    assert(strcmp(vr_config_nvidia_smi_path(), "/usr/bin/nvidia-smi") == 0);
    assert(strcmp(vr_config_embedding_model_root(), "/models/embeddings") == 0);
    assert(vr_config_sau_executable(executable, sizeof(executable), &error));
    assert(strcmp(executable, "/opt/social-auto-upload-rust/.venv/bin/sau") == 0);
    assert(error.code == VR_ERROR_NONE);
}

static void config_path_fields(const vr_config *cfg) {
    assert(strcmp(cfg->sau_runtime_dir, "/fixture/runtime with spaces///") == 0);
    assert(strcmp(cfg->sau_cookies_dir, "/fixture/cookies") == 0);
    assert(strcmp(cfg->sau_executable, "/fixture/runtime with spaces/.venv/bin/sau") == 0);
    assert(strcmp(cfg->systemctl_path, "/fixture/systemctl") == 0);
    assert(strcmp(cfg->nvidia_smi_path, "/fixture/nvidia-smi") == 0);
    assert(strcmp(cfg->embedding_model_root, "/fixture/models") == 0);
}

static void config_paths(void) {
    static const char *const keys[] = {"SAU_RUNTIME_DIR", "SAU_COOKIES_DIR", "SAU_EXECUTABLE",
        "SYSTEMCTL_PATH", "NVIDIA_SMI_PATH", "EMBEDDING_MODEL_ROOT"};
    char executable[VR_CONFIG_EXECUTABLE_PATH_CAPACITY];
    vr_config cfg;
    vr_error error;
    /* Lightweight accessors work without any DB/storage/service credentials. */
    env("DATABASE_URL", NULL);
    env("VIDEOROLL_V2_STORAGE_ROOT", NULL);
    env("VIDEOROLL_V2_INTERNAL_TOKEN", NULL);
    env("INTERNAL_API_SECRET", NULL);
    for (size_t i = 0U; i < sizeof(keys) / sizeof(keys[0]); ++i) env(keys[i], NULL);
    config_path_defaults();
    for (size_t i = 0U; i < sizeof(keys) / sizeof(keys[0]); ++i) env(keys[i], "");
    config_path_defaults();
    env("SAU_RUNTIME_DIR", "/fixture/runtime with spaces///");
    env("SAU_COOKIES_DIR", "/fixture/cookies");
    env("SYSTEMCTL_PATH", "/fixture/systemctl");
    env("NVIDIA_SMI_PATH", "/fixture/nvidia-smi");
    env("EMBEDDING_MODEL_ROOT", "/fixture/models");
    assert(strcmp(vr_config_sau_runtime_dir(), "/fixture/runtime with spaces///") == 0);
    assert(strcmp(vr_config_sau_cookies_dir(), "/fixture/cookies") == 0);
    assert(strcmp(vr_config_systemctl_path(), "/fixture/systemctl") == 0);
    assert(strcmp(vr_config_nvidia_smi_path(), "/fixture/nvidia-smi") == 0);
    assert(strcmp(vr_config_embedding_model_root(), "/fixture/models") == 0);
    env("DATABASE_URL", "postgresql://fixture@localhost/fixture");
    env("VIDEOROLL_V2_STORAGE_ROOT", "/fixture/storage");
    env("VIDEOROLL_V2_INTERNAL_TOKEN", "fixture-synthetic-internal-token-long-enough");
    env("INTERNAL_API_SECRET", "fixture-synthetic-legacy-secret-long-enough");
    env("VIDEOROLL_V2_EGRESS_BIND", NULL);
    /* config_compat already established the isolated role/socket fixtures. */
    assert(vr_config_load(&cfg, &error));
    config_path_fields(&cfg);
    assert(vr_config_load_sau_readonly(&cfg, &error));
    config_path_fields(&cfg);
    assert(vr_config_load_egress(&cfg, &error));
    config_path_fields(&cfg);
    assert(vr_config_load_desktop_authorizer(&cfg, &error));
    config_path_fields(&cfg);
    env("SAU_RUNTIME_DIR", "/");
    assert(vr_config_sau_executable(executable, sizeof(executable), &error));
    assert(strcmp(executable, "/.venv/bin/sau") == 0);
    env("SAU_EXECUTABLE", "/custom/sau");
    assert(vr_config_sau_executable(executable, sizeof("/custom/sau"), &error));
    assert(strcmp(executable, "/custom/sau") == 0);
    assert(vr_config_load(&cfg, &error) && strcmp(cfg.sau_executable, "/custom/sau") == 0);
    assert(!vr_config_sau_executable(executable, sizeof("/custom/sau") - 1U, &error));
    assert(error.code == VR_ERROR_INVALID_CONFIGURATION && executable[0] == '\0');
    assert(!vr_config_sau_executable(NULL, sizeof(executable), &error));
    assert(error.code == VR_ERROR_INVALID_ARGUMENT);
    assert(!vr_config_sau_executable(executable, 0U, &error));
    assert(error.code == VR_ERROR_INVALID_ARGUMENT);
    char too_long[VR_CONFIG_EXECUTABLE_PATH_CAPACITY + 1U];
    memset(too_long, 'x', sizeof(too_long) - 1U);
    too_long[sizeof(too_long) - 1U] = '\0';
    env("SAU_EXECUTABLE", too_long);
    assert(!vr_config_load(&cfg, &error) && error.code == VR_ERROR_INVALID_CONFIGURATION);
    env("SAU_EXECUTABLE", NULL);
    env("SAU_RUNTIME_DIR", too_long);
    assert(!vr_config_load_sau_readonly(&cfg, &error) && error.code == VR_ERROR_INVALID_CONFIGURATION);
    for (size_t i = 0U; i < sizeof(keys) / sizeof(keys[0]); ++i) env(keys[i], NULL);
}

static void sau_admission_gates(void) {
    static const char *const gates[]={
        "VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK","VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN",
        "VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH","VIDEOROLL_C_SAU_EXTERNAL_CHECKER",
        "VIDEOROLL_C_SAU_EXTERNAL_LOGIN","VIDEOROLL_C_SAU_EXTERNAL_PUBLISHER",
        "VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX","VIDEOROLL_C_SAU_NATIVE_IMPORT",
        "VIDEOROLL_C_SAU_LOGIN_CANCEL","VIDEOROLL_V2_SAU_BIND",
        "VIDEOROLL_V2_HTTP_SOCKET","VIDEOROLL_C_SAU_DELETE_PROXY_UID",
        "VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET"
    };
    vr_config cfg;vr_error error;
    for(size_t i=0;i<sizeof(gates)/sizeof(gates[0]);++i)env(gates[i],NULL);
    assert(vr_config_load_sau_readonly(&cfg,&error));
    assert(!cfg.sau_external_checker&&!cfg.sau_external_login&&!cfg.sau_external_publisher&&!cfg.sau_login_cancel_allowed);
    env(gates[1],"true");
    assert(!vr_config_load_sau_readonly(&cfg,&error));
    env(gates[1],NULL);env(gates[2],"true");
    assert(!vr_config_load_sau_readonly(&cfg,&error));
    env(gates[0],"true");env(gates[1],"true");env("VIDEOROLL_C_SAU_NATIVE_IMPORT","true");
    assert(vr_config_load_sau_readonly(&cfg,&error));
    assert(cfg.sau_external_checker&&cfg.sau_external_login&&cfg.sau_external_publisher&&cfg.sau_native_import&&cfg.sau_login_cancel_allowed);
    for(size_t i=3;i<6;++i){
        env(gates[i],"true");assert(!vr_config_load_sau_readonly(&cfg,&error));env(gates[i],NULL);
    }
    env("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX","true");
    assert(!vr_config_load_sau_readonly(&cfg,&error));
    env("VIDEOROLL_V2_SAU_ENABLE_BROWSER_OUTBOX",NULL);
    env("VIDEOROLL_V2_SAU_BIND","0.0.0.0:18087");
    env("VIDEOROLL_V2_SAU_ALLOW_CONTAINER_BIND","true");
    assert(!vr_config_load_sau_readonly(&cfg,&error));
    env("VIDEOROLL_V2_SAU_BIND",NULL);env("VIDEOROLL_V2_SAU_ALLOW_CONTAINER_BIND",NULL);
    env("VIDEOROLL_V2_HTTP_SOCKET","/run/vr-fixture/sau.sock");
    env("VIDEOROLL_C_SAU_DELETE_PROXY_UID","10001");
    assert(vr_config_load_sau_readonly(&cfg,&error)&&cfg.sau_account_delete_proxy_uid==10001U);
    env("VIDEOROLL_C_SAU_DELETE_PROXY_UID","0");
    assert(!vr_config_load_sau_readonly(&cfg,&error));
    env("VIDEOROLL_C_SAU_DELETE_PROXY_UID",NULL);env("VIDEOROLL_V2_HTTP_SOCKET",NULL);
    env("VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET","/run/vr-fixture/sau.sock");
    assert(vr_config_load(&cfg,&error)&&!strcmp(cfg.sau_delete_upstream_socket,"/run/vr-fixture/sau.sock"));
    env("VIDEOROLL_C_SAU_DELETE_UPSTREAM_SOCKET","/run/../sau.sock");
    assert(!vr_config_load(&cfg,&error));
    for(size_t i=0;i<sizeof(gates)/sizeof(gates[0]);++i)env(gates[i],NULL);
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
    config_paths();
    sau_admission_gates();
    fernet_compat();
    admin_cookie_compat();
    puts("auth/config runtime compatibility: ok");
    return 0;
}
