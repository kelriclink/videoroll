#include "videoroll/publish_platforms.h"

#include <stdlib.h>
#include <string.h>

/* The same key, defaults, SAU gate and advisory lock as Rust publish_platforms.rs. */
#define PLATFORM_CTE \
    "WITH raw AS (SELECT COALESCE((SELECT value_json FROM app_settings" \
    " WHERE key='publish.platforms'),'{}'::jsonb) AS value), " \
    "normalized AS (SELECT jsonb_build_object(" \
    "'bilibili', CASE WHEN jsonb_typeof(value->'bilibili')='boolean'" \
    " THEN (value->>'bilibili')::boolean ELSE true END," \
    "'douyin', $1::boolean AND COALESCE(value->'douyin'='true'::jsonb,false)," \
    "'xiaohongshu', $1::boolean AND COALESCE(value->'xiaohongshu'='true'::jsonb,false)," \
    "'kuaishou', $1::boolean AND COALESCE(value->'kuaishou'='true'::jsonb,false))" \
    " AS value FROM raw)"

static bool sau_configured(const vr_config *config) {
    return config->social_publish_allowed && config->social_publisher_url != NULL &&
           config->legacy_internal_secret != NULL &&
           strlen(config->legacy_internal_secret) >= 16U &&
           config->social_storage_root != NULL;
}

static bool known_platform(const char *platform) {
    return strcmp(platform, "bilibili") == 0 || strcmp(platform, "douyin") == 0 ||
           strcmp(platform, "xiaohongshu") == 0 || strcmp(platform, "kuaishou") == 0;
}

static bool copy_response(vr_db_result *result, char **json, vr_error *error) {
    size_t length = 0U;
    const char *value;
    if (vr_db_result_rows(result) != 1U ||
        vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish platform result missing");
        return false;
    }
    value = vr_db_result_value(result, 0U, 0U, &length);
    if (value == NULL || length > 1024U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish platform result invalid");
        return false;
    }
    *json = malloc(length + 1U);
    if (*json == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "publish platform result allocation failed");
        return false;
    }
    memcpy(*json, value, length);
    (*json)[length] = '\0';
    return true;
}

bool vr_publish_platforms_json(vr_db_pool *database, const vr_config *config,
                               const char *platform, bool enabled,
                               char **json, vr_error *error) {
    /* Original GET settings::effective materializes all JSONB as serde
     * Value before inspecting booleans. Do not silently project a valid
     * DTO around an invalid ignored field. Keep PUT's query untouched.
     * Size/ambiguous extreme holds are conservative, not exact serde
     * failures; only the four booleans ever leave the database. */
    static const char read_query[] = PLATFORM_CTE
        " SELECT CASE WHEN octet_length(raw.value::text)>2097152 THEN NULL "
        " WHEN jsonb_path_exists(raw.value,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') "
        " OR jsonb_path_exists(raw.value,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN NULL "
        " WHEN jsonb_path_exists(raw.value,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN NULL "
        " ELSE jsonb_build_object('platforms',normalized.value)::text END FROM normalized CROSS JOIN raw";
    static const char update_query[] = PLATFORM_CTE
        " INSERT INTO app_settings(key,value_json,version)"
        " SELECT 'publish.platforms',jsonb_set(value,ARRAY[$2]::text[],"
        " to_jsonb($3::boolean),false),1 FROM normalized"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,"
        " version=app_settings.version+1,updated_at=now()"
        " RETURNING jsonb_build_object('platforms',value_json)::text";
    vr_db_transaction *transaction = NULL;
    vr_db_result *result = NULL;
    const char *parameters[3];
    bool allowed;
    bool succeeded = false;

    if (json == NULL || config == NULL || database == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish platform request");
        return false;
    }
    *json = NULL;
    vr_error_clear(error);
    allowed = sau_configured(config);
    parameters[0] = allowed ? "true" : "false";
    if (platform == NULL) {
        if (vr_db_query_params(database, read_query, 1, parameters, &result, error))
            succeeded = copy_response(result, json, error);
        vr_db_result_free(result);
        return succeeded;
    }
    if (!known_platform(platform)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "unsupported publishing platform");
        return false;
    }
    if (strcmp(platform, "bilibili") != 0 && enabled && !allowed) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "SAU publishing requires explicit opt-in, a sidecar, internal secret and shared media root");
        return false;
    }
    parameters[1] = platform;
    parameters[2] = enabled ? "true" : "false";
    if (!vr_db_transaction_begin(database, &transaction, error)) goto done;
    if (!vr_db_transaction_query(transaction,
          "SELECT pg_advisory_xact_lock(hashtextextended('vr2.publish.platforms',0))",
          0, NULL, &result, error)) goto done;
    vr_db_result_free(result);
    result = NULL;
    if (!vr_db_transaction_query(transaction, update_query, 3, parameters, &result, error) ||
        !copy_response(result, json, error)) goto done;
    succeeded = vr_db_transaction_commit(transaction, error);
    transaction = NULL;
done:
    vr_db_result_free(result);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    if (!succeeded) { free(*json); *json = NULL; }
    return succeeded;
}
