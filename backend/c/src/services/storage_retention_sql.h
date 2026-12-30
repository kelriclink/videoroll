#ifndef VR_STORAGE_RETENTION_SQL_H
#define VR_STORAGE_RETENTION_SQL_H

/* One projection for settings reads and the Worker: only a JSON i64 can
 * opt into retention. Missing or malformed values retain published media. */
#define VR_STORAGE_RETENTION_CTE \
        "WITH raw AS (SELECT COALESCE((SELECT value_json FROM app_settings" \
        " WHERE key='storage.retention'),'{}'::jsonb) AS value_json)," \
        " parsed AS (SELECT CASE WHEN jsonb_typeof(value_json->'asset_ttl_days')='number'" \
        " AND (value_json->>'asset_ttl_days') ~ '^-?[0-9]+$' THEN" \
        " CASE WHEN (value_json->>'asset_ttl_days')::numeric BETWEEN" \
        " -9223372036854775808::numeric AND 9223372036854775807::numeric THEN" \
        " greatest(0::numeric,least(3650::numeric,(value_json->>'asset_ttl_days')::numeric))::bigint" \
        " ELSE 0::bigint END" \
        " ELSE 0::bigint END AS days FROM raw)"

#endif
