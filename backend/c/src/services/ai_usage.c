#include "videoroll/ai_usage.h"

#include "videoroll/json.h"
#include "../infra/serde_number.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_AI_USAGE_JSON_LIMIT (4U * 1024U * 1024U)
#define VR_AI_USAGE_REQUEST_LIMIT (2U * 1024U * 1024U)

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} ai_json_buffer;

static bool copy_json_result(const vr_db_result *result, char **json,
                             size_t *json_length, vr_error *error) {
    const char *raw;
    size_t length = 0U;
    char *copy;
    if (result == NULL || json == NULL || json_length == NULL ||
        vr_db_result_rows(result) != 1U || vr_db_result_columns(result) == 0U ||
        vr_db_result_is_null(result, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "AI usage query returned no JSON result");
        return false;
    }
    raw = vr_db_result_value(result, 0U, 0U, &length);
    if (raw == NULL || length > VR_AI_USAGE_JSON_LIMIT) {
        vr_error_set(error, VR_ERROR_INTERNAL,
                     "AI usage response exceeds the configured byte limit");
        return false;
    }
    copy = malloc(length + 1U);
    if (copy == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to copy AI usage response");
        return false;
    }
    memcpy(copy, raw, length);
    copy[length] = '\0';
    *json = copy;
    *json_length = length;
    return true;
}

static bool query_json(vr_db_pool *database, const char *sql, int count,
                       const char *const parameters[], char **json,
                       size_t *json_length, vr_error *error) {
    vr_db_result *result = NULL;
    bool succeeded;
    if (!vr_db_query_params(database, sql, count, parameters, &result, error)) {
        return false;
    }
    succeeded = copy_json_result(result, json, json_length, error);
    vr_db_result_free(result);
    return succeeded;
}

bool vr_ai_usage_pricing_json(vr_db_pool *database, char **json,
                              size_t *json_length, vr_error *error) {
    static const char query[] =
        "SELECT jsonb_build_object('models',COALESCE(("
        " SELECT value_json->'models' FROM app_settings"
        " WHERE key='ai.usage.pricing' AND jsonb_typeof(value_json->'models')='object'"
        "),'{}'::jsonb))::text";
    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid AI pricing query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    return query_json(database, query, 0, NULL, json, json_length, error);
}

/* Rust decodes the entire stored Value, including unused fields, before
 * projecting models. Use the shared serde-compatible number codec rather
 * than rejecting valid long decimals (including rates written by old C). */
bool vr_ai_usage_pricing_get_json(vr_db_pool *database, char **json,
                                  size_t *json_length, vr_error *error) {
    static const char query[] =
        "SELECT COALESCE((SELECT value_json FROM app_settings"
        " WHERE key='ai.usage.pricing'),'{}'::jsonb)::text";
    static const char prefix[] = "{\"models\":";
    char *raw = NULL, *canonical = NULL, *models_json = NULL, *output = NULL;
    size_t raw_len = 0U, canonical_len = 0U, models_len = 0U;
    vr_json_document *document = NULL;
    bool ok = false;
    if (database == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid AI pricing GET query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!query_json(database, query, 0, NULL, &raw, &raw_len, error) ||
        !vr_json_canonicalize_serde(raw, raw_len, VR_AI_USAGE_REQUEST_LIMIT,
                                     &canonical, &canonical_len, error) ||
        !vr_json_parse(canonical, canonical_len, VR_AI_USAGE_REQUEST_LIMIT, &document, error))
        goto done;
    vr_json_value models = vr_json_object_get_value(document, vr_json_root_value(document), "models");
    /* Canonical output is compact and object keys are sorted. Serialize the
     * subobject without re-decoding its floating-point tokens. */
    if (vr_json_value_is_object(document, models) &&
        !vr_json_value_write(document, models, VR_AI_USAGE_JSON_LIMIT,
                             &models_json, &models_len, error)) goto done;
    if (models_json == NULL) models_len = 2U;
    output = malloc(sizeof(prefix) + models_len + 1U);
    if (output == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate AI pricing response");
        goto done;
    }
    memcpy(output, prefix, sizeof(prefix) - 1U);
    memcpy(output + sizeof(prefix) - 1U, models_json ? models_json : "{}", models_len);
    output[sizeof(prefix) - 1U + models_len] = '}';
    output[sizeof(prefix) + models_len] = '\0';
    *json = output;
    *json_length = sizeof(prefix) + models_len;
    ok = true;
done:
    free(raw);
    free(canonical);
    free(models_json);
    vr_json_document_free(document);
    if (!ok && error->code == VR_ERROR_INVALID_ARGUMENT)
        vr_error_set(error, VR_ERROR_INTERNAL, "invalid persisted AI pricing JSON");
    return ok;
}

static bool buffer_reserve(ai_json_buffer *buffer, size_t additional,
                           vr_error *error) {
    size_t needed;
    size_t capacity;
    char *resized;
    if (additional > VR_AI_USAGE_JSON_LIMIT - buffer->length) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "AI pricing configuration exceeds the byte limit");
        return false;
    }
    needed = buffer->length + additional;
    if (needed <= buffer->capacity) return true;
    capacity = buffer->capacity == 0U ? 512U : buffer->capacity;
    while (capacity < needed) {
        if (capacity > VR_AI_USAGE_JSON_LIMIT / 2U) {
            capacity = VR_AI_USAGE_JSON_LIMIT;
            break;
        }
        capacity *= 2U;
    }
    resized = realloc(buffer->data, capacity + 1U);
    if (resized == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate AI pricing configuration");
        return false;
    }
    buffer->data = resized;
    buffer->capacity = capacity;
    return true;
}

static bool buffer_append(ai_json_buffer *buffer, const char *value,
                          size_t length, vr_error *error) {
    if (!buffer_reserve(buffer, length, error)) return false;
    memcpy(buffer->data + buffer->length, value, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static bool buffer_append_cstr(ai_json_buffer *buffer, const char *value,
                               vr_error *error) {
    return buffer_append(buffer, value, strlen(value), error);
}

static bool append_json_string(ai_json_buffer *buffer, const char *value,
                               size_t length, vr_error *error) {
    static const char hex[] = "0123456789abcdef";
    size_t index;
    if (!buffer_append_cstr(buffer, "\"", error)) return false;
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)value[index];
        char escaped[6];
        if (byte == '"' || byte == '\\') {
            const char pair[2] = {'\\', (char)byte};
            if (!buffer_append(buffer, pair, sizeof(pair), error)) return false;
        } else if (byte < 0x20U) {
            escaped[0] = '\\'; escaped[1] = 'u'; escaped[2] = '0'; escaped[3] = '0';
            escaped[4] = hex[byte >> 4U]; escaped[5] = hex[byte & 0x0fU];
            if (!buffer_append(buffer, escaped, sizeof(escaped), error)) return false;
        } else if (!buffer_append(buffer, (const char *)&value[index], 1U, error)) {
            return false;
        }
    }
    return buffer_append_cstr(buffer, "\"", error);
}

static bool trim_unicode_space(const char *value, size_t length,
                               size_t *start, size_t *trimmed_length) {
    int32_t left = 0;
    int32_t right;
    if (value == NULL || start == NULL || trimmed_length == NULL ||
        length > (size_t)INT32_MAX) return false;
    right = (int32_t)length;
    while (left < right) {
        int32_t cursor = left;
        UChar32 character;
        U8_NEXT((const uint8_t *)value, cursor, right, character);
        if (character < 0 || !u_isUWhiteSpace(character)) break;
        left = cursor;
    }
    while (right > left) {
        int32_t cursor = right;
        UChar32 character;
        U8_PREV((const uint8_t *)value, left, cursor, character);
        if (character < 0 || !u_isUWhiteSpace(character)) break;
        right = cursor;
    }
    *start = (size_t)left;
    *trimmed_length = (size_t)(right - left);
    return true;
}

static bool empty_after_unicode_trim(const char *value, size_t length) {
    size_t start;
    size_t trimmed_length;
    return trim_unicode_space(value, length, &start, &trimmed_length) &&
           trimmed_length == 0U;
}

static bool parse_price(const vr_json_document *document, vr_json_value object,
                        const char *field, double *price, vr_error *error) {
    vr_json_value value = vr_json_object_get_value(document, object, field);
    const char *text;
    size_t text_length;
    char *serialized = NULL;
    size_t serialized_length = 0U;
    char *end = NULL;
    double parsed;
    if (value == NULL) {
        *price = 0.0;
        return true;
    }
    if (vr_json_value_is_string(document, value, &text, &text_length)) {
        if (empty_after_unicode_trim(text, text_length)) {
            *price = 0.0;
            return true;
        }
        if (memchr(text, '\0', text_length) != NULL) goto invalid;
        errno = 0;
        parsed = strtod(text, &end);
        if (end == text || (size_t)(end - text) != text_length) goto invalid;
    } else {
        if (!vr_json_value_write(document, value, 1024U, &serialized,
                                 &serialized_length, error)) return false;
        if (serialized_length == 4U && memcmp(serialized, "null", 4U) == 0) {
            free(serialized);
            *price = 0.0;
            return true;
        }
        if (serialized_length == 0U ||
            !((serialized[0] >= '0' && serialized[0] <= '9') || serialized[0] == '-')) {
            free(serialized);
            goto invalid;
        }
        errno = 0;
        parsed = strtod(serialized, &end);
        if (end == serialized || *end != '\0') {
            free(serialized);
            goto invalid;
        }
        free(serialized);
    }
    if (!isfinite(parsed) || parsed < 0.0) goto invalid;
    *price = parsed;
    return true;
invalid:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid AI model pricing");
    return false;
}

static bool append_price(ai_json_buffer *buffer, double value, vr_error *error) {
    char number[64];
    yyjson_val real = {0};
    size_t written = yyjson_set_real(&real, value) ? vr_serde_write_number(&real, number) : 0U;
    if (written == 0U) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to serialize AI model pricing");
        return false;
    }
    return buffer_append(buffer, number, written, error);
}

bool vr_ai_usage_pricing_update_json(vr_db_pool *database,
                                     const char *request_body,
                                     size_t request_body_length, char **json,
                                     size_t *json_length, vr_error *error) {
    static const char insert_query[] =
        "INSERT INTO app_settings(key,value_json,version)"
        " VALUES('ai.usage.pricing',$1::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,"
        " version=app_settings.version+1,updated_at=now()"
        " RETURNING jsonb_build_object('models',value_json->'models')::text";
    vr_json_document *document = NULL;
    vr_json_value root;
    vr_json_value models;
    ai_json_buffer normalized = {0};
    size_t count;
    size_t index;
    vr_db_result *result = NULL;
    bool succeeded = false;
    if (database == NULL || request_body == NULL || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid AI pricing update arguments");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    if (!vr_json_parse(request_body, request_body_length, VR_AI_USAGE_REQUEST_LIMIT,
                       &document, error)) {
        vr_error_set(error, VR_ERROR_INVALID_CONFIGURATION, "invalid AI pricing JSON body");
        return false;
    }
    root = vr_json_root_value(document);
    models = vr_json_object_get_value(document, root, "models");
    if (!vr_json_value_is_object(document, models)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "models must be an object");
        goto done;
    }
    count = vr_json_value_size(document, models);
    if (!buffer_append_cstr(&normalized, "{\"models\":{", error)) goto done;
    for (index = 0U; index < count; ++index) {
        const char *name;
        size_t name_length;
        size_t trimmed_start;
        size_t trimmed_length;
        vr_json_value price;
        double input_rate;
        double output_rate;
        if (!vr_json_object_entry_at(document, models, index, &name, &name_length,
                                     &price) ||
            !trim_unicode_space(name, name_length, &trimmed_start, &trimmed_length) ||
            trimmed_length == 0U || trimmed_length > 320U ||
            !vr_json_value_is_object(document, price)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "each pricing model must have a non-empty model key and object value");
            goto done;
        }
        if (!parse_price(document, price, "input_per_million_usd", &input_rate, error) ||
            !parse_price(document, price, "output_per_million_usd", &output_rate, error)) {
            goto done;
        }
        if (index != 0U && !buffer_append_cstr(&normalized, ",", error)) goto done;
        if (!append_json_string(&normalized, name + trimmed_start,
                                trimmed_length, error) ||
            !buffer_append_cstr(&normalized, ":{\"input_per_million_usd\":", error) ||
            !append_price(&normalized, input_rate, error) ||
            !buffer_append_cstr(&normalized, ",\"output_per_million_usd\":", error) ||
            !append_price(&normalized, output_rate, error) ||
            !buffer_append_cstr(&normalized, "}", error)) goto done;
    }
    if (!buffer_append_cstr(&normalized, "}}", error)) goto done;
    {
        const char *parameters[1] = {normalized.data};
        if (!vr_db_query_params(database, insert_query, 1, parameters,
                                &result, error)) goto done;
    }
    succeeded = copy_json_result(result, json, json_length, error);
done:
    vr_db_result_free(result);
    vr_json_document_free(document);
    free(normalized.data);
    return succeeded;
}

/* Rust summary USD is a typed f64, not an opaque JSONB numeric. PG's
 * round-trip double text needs a decimal marker when lexically integral;
 * JSON (not JSONB) aggregation preserves that marker in the response. */
#define USAGE_USD_TEXT(micros) "(" micros "::double precision/1000000.0)::text"
#define USAGE_USD_JSON(micros) \
    "(CASE WHEN " USAGE_USD_TEXT(micros) " ~ '^-?[0-9]+$' THEN " \
    USAGE_USD_TEXT(micros) "||'.0' ELSE " USAGE_USD_TEXT(micros) " END)::json"
#define USAGE_DATE_OK(date) \
    "(isfinite(" date ") AND " date ">='0001-01-01T00:00:00Z'::timestamptz" \
    " AND " date "<'10000-01-01T00:00:00Z'::timestamptz)"
#define USAGE_DATE_JSON(date) \
    "CASE WHEN " USAGE_DATE_OK(date) " THEN " \
    "to_char(" date " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||" \
    " CASE WHEN extract(microseconds from " date ")::bigint%1000000=0 THEN 'Z'" \
    " WHEN extract(microseconds from " date ")::bigint%1000=0 THEN" \
    " to_char(" date " AT TIME ZONE 'UTC','.MS\"Z\"') ELSE" \
    " to_char(" date " AT TIME ZONE 'UTC','.US\"Z\"') END END"

bool vr_ai_usage_summary_json(vr_db_pool *database, int64_t hours,
                              int64_t recent_limit, char **json,
                              size_t *json_length, vr_error *error) {
    static const char query_prefix[] =
        "WITH settings AS ("
        " SELECT CASE WHEN jsonb_typeof(value_json->'models')='object'"
        " THEN value_json->'models' ELSE '{}'::jsonb END AS models"
        " FROM app_settings WHERE key='ai.usage.pricing'"
        " UNION ALL SELECT '{}'::jsonb WHERE NOT EXISTS("
        "  SELECT 1 FROM app_settings WHERE key='ai.usage.pricing')"
        "), events AS ("
        " SELECT * FROM ai_usage_events"
        " WHERE created_at >= now()-($1::integer*interval '1 hour')"
        "), groups AS ("
        " SELECT provider,model,COUNT(*)::bigint AS requests,"
        " COUNT(*) FILTER(WHERE NOT success)::bigint AS failures,"
        " COALESCE(SUM(input_tokens),0)::bigint AS input_tokens,"
        " COALESCE(SUM(output_tokens),0)::bigint AS output_tokens,"
        " COALESCE(SUM(total_tokens),0)::bigint AS total_tokens,"
        " COALESCE(SUM(estimated_cost_microusd),0)::bigint AS stored_cost,"
        " COUNT(estimated_cost_microusd)::bigint AS stored_priced,"
        " COUNT(*) FILTER(WHERE estimated_cost_microusd IS NULL)::bigint AS unpriced,"
        " COALESCE(SUM(input_tokens) FILTER(WHERE estimated_cost_microusd IS NULL),0)::bigint AS unpriced_input,"
        " COALESCE(SUM(output_tokens) FILTER(WHERE estimated_cost_microusd IS NULL),0)::bigint AS unpriced_output"
        " FROM events GROUP BY provider,model"
        "), rates AS ("
        " SELECT g.*,p.price,"
        " CASE WHEN jsonb_typeof(p.price->'input_per_million_usd')='number'"
        " THEN (p.price->>'input_per_million_usd')::double precision END AS input_rate,"
        " CASE WHEN jsonb_typeof(p.price->'output_per_million_usd')='number'"
        " THEN (p.price->>'output_per_million_usd')::double precision END AS output_rate"
        " FROM groups g CROSS JOIN settings s CROSS JOIN LATERAL (SELECT"
        " COALESCE(s.models->(g.provider||':'||g.model),s.models->g.model) AS price) p"
        "), group_raw AS ("
        " SELECT r.*,CASE WHEN input_rate>=0 AND output_rate>=0"
        " AND input_rate<'Infinity'::double precision AND output_rate<'Infinity'::double precision"
        " THEN unpriced_input::double precision*input_rate+unpriced_output::double precision*output_rate"
        " END AS raw_cost FROM rates r"
        "), group_estimates AS ("
        " SELECT r.*,CASE WHEN raw_cost>'-Infinity'::double precision"
        " AND raw_cost<'Infinity'::double precision THEN"
        " LEAST(9223372036854775807::numeric,"
        " CASE WHEN GREATEST(raw_cost,0.0)-floor(GREATEST(raw_cost,0.0))<0.5"
        " THEN floor(GREATEST(raw_cost,0.0))::numeric"
        " WHEN GREATEST(raw_cost,0.0)-floor(GREATEST(raw_cost,0.0))>0.5"
        " THEN floor(GREATEST(raw_cost,0.0))::numeric+1"
        " WHEN mod(floor(GREATEST(raw_cost,0.0))::numeric,2)=0"
        " THEN floor(GREATEST(raw_cost,0.0))::numeric"
        " ELSE floor(GREATEST(raw_cost,0.0))::numeric+1 END)::bigint END AS reconstructed"
        " FROM group_raw r"
        "), model_totals AS ("
        " SELECT provider,model,requests,failures,input_tokens,output_tokens,total_tokens,"
        " CASE WHEN reconstructed IS NULL THEN stored_cost"
        " ELSE LEAST(9223372036854775807::numeric,GREATEST(-9223372036854775808::numeric,"
        " stored_cost::numeric+reconstructed::numeric))"
        " END AS cost,stored_priced+CASE WHEN reconstructed IS NULL THEN 0 ELSE unpriced END AS priced"
        " FROM group_estimates"
        "), totals AS ("
        " SELECT COALESCE(SUM(requests),0)::bigint AS requests,"
        " COALESCE(SUM(failures),0)::bigint AS failures,"
        " COALESCE(SUM(input_tokens),0)::bigint AS input_tokens,"
        " COALESCE(SUM(output_tokens),0)::bigint AS output_tokens,"
        " COALESCE(SUM(total_tokens),0)::bigint AS total_tokens,"
        " LEAST(9223372036854775807::numeric,GREATEST(-9223372036854775808::numeric,"
        " COALESCE(SUM(cost),0)::numeric)) AS cost,COALESCE(SUM(priced),0)::bigint AS priced"
        " FROM model_totals"
        "), by_model AS ("
        " SELECT COALESCE(json_agg(json_build_object('provider',provider,'model',model,"
        " 'requests',requests,'failures',failures,'input_tokens',input_tokens,"
        " 'output_tokens',output_tokens,'total_tokens',total_tokens,"
        " 'estimated_cost_usd',CASE WHEN priced>0 THEN " USAGE_USD_JSON("cost") " END)"
        " ORDER BY requests DESC,provider COLLATE \"C\",model COLLATE \"C\"),'[]'::json) AS value FROM model_totals";
    static const char query_suffix[] =
        "), by_status AS ("
        " SELECT COALESCE(jsonb_agg(jsonb_build_object('status_code',status_code,'count',count)"
        " ORDER BY count DESC,status_code ASC NULLS FIRST),'[]'::jsonb) AS value FROM ("
        "  SELECT status_code,COUNT(*)::bigint AS count FROM events WHERE NOT success"
        "  GROUP BY status_code) errors"
        "), recent_rates AS ("
        " SELECT e.*,p.price,"
        " CASE WHEN jsonb_typeof(p.price->'input_per_million_usd')='number'"
        " THEN (p.price->>'input_per_million_usd')::double precision END AS input_rate,"
        " CASE WHEN jsonb_typeof(p.price->'output_per_million_usd')='number'"
        " THEN (p.price->>'output_per_million_usd')::double precision END AS output_rate"
        " FROM (SELECT * FROM events ORDER BY created_at DESC,id DESC LIMIT $2::integer) e"
        " CROSS JOIN settings s CROSS JOIN LATERAL (SELECT"
        " COALESCE(s.models->(e.provider||':'||e.model),s.models->e.model) AS price) p"
        "), recent_raw AS ("
        " SELECT r.*,CASE WHEN input_rate>=0 AND output_rate>=0"
        " AND input_rate<'Infinity'::double precision AND output_rate<'Infinity'::double precision"
        " THEN input_tokens::double precision*input_rate+output_tokens::double precision*output_rate"
        " END AS raw_cost FROM recent_rates r"
        "), recent_estimates AS ("
        " SELECT r.*,CASE WHEN raw_cost>'-Infinity'::double precision"
        " AND raw_cost<'Infinity'::double precision THEN"
        " LEAST(9223372036854775807::numeric,"
        " CASE WHEN GREATEST(raw_cost,0.0)-floor(GREATEST(raw_cost,0.0))<0.5"
        " THEN floor(GREATEST(raw_cost,0.0))::numeric"
        " WHEN GREATEST(raw_cost,0.0)-floor(GREATEST(raw_cost,0.0))>0.5"
        " THEN floor(GREATEST(raw_cost,0.0))::numeric+1"
        " WHEN mod(floor(GREATEST(raw_cost,0.0))::numeric,2)=0"
        " THEN floor(GREATEST(raw_cost,0.0))::numeric"
        " ELSE floor(GREATEST(raw_cost,0.0))::numeric+1 END)::bigint END AS reconstructed"
        " FROM recent_raw r";
    static const char query_projection[] =
        "), recent AS ("
        " SELECT COALESCE(json_agg(json_build_object('id',id::text,'task_id',task_id::text,"
        " 'provider',provider,'model',model,'operation',operation,'success',success,"
        " 'status_code',status_code,'input_tokens',input_tokens,'output_tokens',output_tokens,"
        " 'total_tokens',total_tokens,'latency_ms',latency_ms,"
        " 'estimated_cost_usd',CASE WHEN estimated_cost_microusd IS NOT NULL"
        " THEN " USAGE_USD_JSON("estimated_cost_microusd")
        " WHEN reconstructed IS NOT NULL THEN " USAGE_USD_JSON("reconstructed") " END,"
        " 'error_type',error_type,'error_message',error_message,'created_at'," USAGE_DATE_JSON("created_at") ")"
        " ORDER BY created_at DESC,id DESC),'[]'::json) AS value,"
        " COALESCE(bool_and(" USAGE_DATE_OK("created_at") "),true) AS dates_ok,"
        " COALESCE(bool_or(estimated_cost_microusd IS NOT NULL OR reconstructed IS NOT NULL),false) AS has_priced"
        " FROM recent_estimates"
        ")"
        " SELECT CASE WHEN r.dates_ok AND ((t.priced=0 AND NOT r.has_priced)"
        " OR current_setting('extra_float_digits')::integer>0) THEN"
        " json_build_object('hours',$1::integer,'requests',t.requests,"
        " 'successes',t.requests-t.failures,'failures',t.failures,"
        " 'input_tokens',t.input_tokens,'output_tokens',t.output_tokens,'total_tokens',t.total_tokens,"
        " 'priced_requests',t.priced,'estimated_cost_usd',CASE WHEN t.priced>0"
        " THEN " USAGE_USD_JSON("t.cost") " END,"
        " 'by_model',m.value,'by_status',s.value,'recent',r.value)::text END"
        " FROM totals t CROSS JOIN by_model m CROSS JOIN by_status s CROSS JOIN recent r";
    /* Expanded typed wire projections add fixed SQL text, not user input. */
    char query[12288];
    char hours_text[24];
    char limit_text[24];
    const char *parameters[2];
    int query_length;
    if (database == NULL || hours < 1 || hours > 2160 || recent_limit < 1 ||
        recent_limit > 200 || json == NULL || json_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid AI usage query");
        return false;
    }
    *json = NULL;
    *json_length = 0U;
    query_length = snprintf(query, sizeof(query), "%s%s%s", query_prefix, query_suffix, query_projection);
    if (query_length < 0 || (size_t)query_length >= sizeof(query)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to format AI usage SQL");
        return false;
    }
    if (snprintf(hours_text, sizeof(hours_text), "%lld", (long long)hours) < 1 ||
        snprintf(limit_text, sizeof(limit_text), "%lld", (long long)recent_limit) < 1) {
        vr_error_set(error, VR_ERROR_INTERNAL, "unable to format AI usage query");
        return false;
    }
    parameters[0] = hours_text;
    parameters[1] = limit_text;
    return query_json(database, query, 2, parameters, json, json_length, error);
}
