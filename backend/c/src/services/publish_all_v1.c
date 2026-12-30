#include "publish_all_v1.h"
#include "bilibili_direct_private.h"
#include "social_publish_v1.h"
#include "subtitle_request.h"
#include "videoroll/json.h"
#include "videoroll/publish_meta.h"
#include "videoroll/sau_direct_admission.h"
#include "videoroll/task_read.h"

#include <stdlib.h>
#include <string.h>

#define REQUEST_LIMIT (2U * 1024U * 1024U)
#define OPTIONS_LIMIT 16384U
#define TARGET_LIMIT 4U

typedef struct {
    char account[37];
    char *meta;
    char *options;
    vr_bili_direct_candidate bili_candidate;
    yyjson_doc *bili_plan;
    char *bili_parts;
    vr_bili_prepared_publish bili;
} mixed_target;

static int fail(vr_error *error, int status, const char *message) {
    vr_error_set(error, status == 400 ? VR_ERROR_INVALID_ARGUMENT :
        status == 404 ? VR_ERROR_NOT_FOUND : status == 409 ? VR_ERROR_CONFLICT :
        status == 503 ? VR_ERROR_UNAVAILABLE : VR_ERROR_INTERNAL, "%s", message);
    return status;
}

static void target_clear(mixed_target *target) {
    free(target->meta);
    free(target->options);
    free(target->bili_parts);
    yyjson_doc_free(target->bili_plan);
    vr_bili_direct_candidate_clear(&target->bili_candidate);
}

static const char *string(yyjson_val *value) {
    const char *s = yyjson_get_str(value);
    return s && strlen(s) == yyjson_get_len(value) ? s : NULL;
}

static yyjson_val *target_value(yyjson_val *request, const char *map,
                                const char *platform, const char *fallback) {
    yyjson_val *value = yyjson_obj_get(yyjson_obj_get(request, map), platform);
    if (value || !fallback) return value;
    value = yyjson_obj_get(request, fallback);
    return yyjson_is_null(value) ? NULL : value;
}

static char *canonical_json(const char *input, size_t length, vr_error *error) {
    vr_json_document *doc = NULL;
    char *output = NULL;
    size_t size = 0U;
    if (vr_json_parse(input, length, REQUEST_LIMIT, &doc, error) &&
        !vr_json_write_canonical(doc, REQUEST_LIMIT, &output, &size, error)) {
        free(output);
        output = NULL;
    }
    vr_json_document_free(doc);
    return output;
}

static bool add_storage_ref(yyjson_mut_doc *doc, yyjson_mut_val *request,
                            const char *name, const char *key) {
    if (!key) return yyjson_mut_obj_add_null(doc, request, name);
    yyjson_mut_val *ref = yyjson_mut_obj(doc);
    return ref && yyjson_mut_obj_add_str(doc, ref, "type", "storage") &&
        yyjson_mut_obj_add_str(doc, ref, "key", key) &&
        yyjson_mut_obj_add_val(doc, request, name, ref);
}

static char *bili_request(const char *task, const char *account, const char *video,
    const char *cover, const char *mode, const char *meta, yyjson_val *parts, size_t *length) {
    yyjson_doc *metadata = yyjson_read(meta, strlen(meta), 0);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    char *body = NULL;
    if (!metadata || !root || !yyjson_mut_obj_add_str(doc, root, "task_id", task) ||
        !(account ? yyjson_mut_obj_add_str(doc, root, "account_id", account) :
                    yyjson_mut_obj_add_null(doc, root, "account_id")) ||
        !add_storage_ref(doc, root, "video", video) || !add_storage_ref(doc, root, "cover", cover) ||
        !yyjson_mut_obj_add_str(doc, root, "typeid_mode", mode) ||
        !yyjson_mut_obj_add_val(doc, root, "video_parts", yyjson_is_arr(parts) ?
                              yyjson_val_mut_copy(doc, parts) : yyjson_mut_arr(doc)) ||
        !yyjson_mut_obj_add_val(doc, root, "meta", yyjson_val_mut_copy(doc, yyjson_doc_get_root(metadata))))
        goto done;
    yyjson_mut_doc_set_root(doc, root);
    body = yyjson_mut_write(doc, 0, length);
done:
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(metadata);
    return body;
}

static int prepare_bili(vr_db_pool *db, const vr_config *cfg, const char *task,
    const char *video, const char *cover, yyjson_val *request, yyjson_val *meta,
    yyjson_val *options, mixed_target *target, const atomic_bool *cancel, vr_error *error) {
    vr_json_payload saved = {0};
    char *raw = NULL, *normalized = NULL, *lhs = NULL, *rhs = NULL, *body = NULL;
    size_t length = 0U;
    int status = 500;
    const vr_task_read_status read = vr_task_publish_meta_json(db, cfg->storage_root, task, &saved, error);
    if (read == VR_TASK_READ_NOT_FOUND) {
        status = fail(error, 404, "resource not found: task not found");
        goto done;
    }
    if (read != VR_TASK_READ_OK && read != VR_TASK_READ_ITEM_NOT_FOUND) {
        if (error->code == VR_ERROR_INVALID_ARGUMENT) status = 400;
        goto done;
    }
    if (meta) {
        raw = yyjson_val_write(meta, 0, &length);
        if (!raw) goto done;
        if (!vr_publish_meta_normalize_json(raw, length, &normalized, error)) {
            status = error->code == VR_ERROR_INVALID_ARGUMENT ? 400 : 500;
            goto done;
        }
    }
    if (saved.data && normalized) {
        lhs = canonical_json(saved.data, saved.length, error);
        rhs = canonical_json(normalized, strlen(normalized), error);
        if (!lhs || !rhs) goto done;
        if (strcmp(lhs, rhs) != 0) {
            status = fail(error, 409, "conflict: save changed Bilibili draft first");
            goto done;
        }
    }
    const char *selected = saved.data ? saved.data : normalized;
    if (!selected) {
        status = fail(error, 400, "invalid input: Bilibili metadata missing");
        goto done;
    }
    yyjson_val *mode_option = yyjson_obj_get(options, "typeid_mode");
    if (yyjson_obj_size(options) > (mode_option ? 1U : 0U)) {
        status = fail(error, 400, "invalid input: unsupported Bilibili option");
        goto done;
    }
    yyjson_val *mode_value = mode_option ? mode_option : yyjson_obj_get(request, "typeid_mode");
    const char *mode = string(mode_value);
    if (!mode && (mode_option || (mode_value && !yyjson_is_null(mode_value)))) {
        status = fail(error, 400, "invalid input: typeid_mode must be a string");
        goto done;
    }
    body = bili_request(task, *target->account ? target->account : NULL, video, cover,
        mode ? mode : "meta", selected, yyjson_obj_get(request, "video_parts"), &length);
    if (!body) goto done;
    bool plain = false;
    status = vr_bili_direct_prepare_v1(db, cfg, body, length, cancel, &target->bili_candidate, &plain, error);
    if (plain) status = fail(error, 400, "invalid input: invalid Bilibili mixed target");
    if (status != 200) goto done;
    const char *plan = target->bili_candidate.media_plan_json;
    if (plan) target->bili_plan = yyjson_read(plan, strlen(plan), 0);
    if (!target->bili_plan || !vr_bili_direct_project(&target->bili_candidate, cfg,
            target->bili_plan, &target->bili, &target->bili_parts)) {
        status = fail(error, 500, "internal server error");
        goto done;
    }
    status = vr_publish_review_ensure_approved_v1(db, cfg->storage_root, task,
        target->bili.archive_meta_json, cancel, error);
done:
    free(body);
    free(lhs);
    free(rhs);
    free(raw);
    free(normalized);
    free(saved.data);
    return status;
}

static int prepare_social(vr_db_pool *db, const vr_config *cfg, const char *task,
    const char *platform, yyjson_val *meta, mixed_target *target,
    const atomic_bool *cancel, vr_error *error) {
    vr_db_result *rows = NULL;
    if (!vr_db_query_params(db, "SELECT COALESCE((SELECT value_json->($1::text)='true'::jsonb"
        " FROM app_settings WHERE key='publish.platforms'),false)", 1, &platform, &rows, error)) {
        vr_db_result_free(rows);
        return 500;
    }
    const char *value = vr_db_result_value(rows, 0U, 0U, NULL);
    bool enabled = value && strcmp(value, "t") == 0;
    vr_db_result_free(rows);
    if (!enabled) return fail(error, 409, "conflict: SAU target disabled");
    if (!*target->account) return fail(error, 400, "invalid input: explicit SAU account required");
    if (!meta) return fail(error, 400, "invalid input: explicit SAU metadata required");
    if (!yyjson_is_obj(meta)) return fail(error, 400, "invalid input: meta must be a JSON object <=64 KiB");
    size_t length = 0U;
    char *raw = yyjson_val_write(meta, 0, &length);
    if (!raw) return fail(error, 500, "internal server error");
    int status = vr_sau_normalize_meta_prepared(platform, raw, length, &target->meta, error);
    free(raw);
    if (status != 200) return status;
    return vr_publish_review_ensure_social_v1(db, cfg->storage_root, task, target->meta, cancel, error);
}

int vr_publish_all_mixed_v1(vr_db_pool *db, const vr_config *cfg, const char *task,
    const char *request_json, const char *fingerprint, const atomic_bool *cancel,
    char **response, vr_error *error) {
    if (!cfg->social_publish_allowed)
        return fail(error, 503, "service unavailable: SAU publishing has not been explicitly enabled");
    if (!cfg->social_publisher_url || !cfg->legacy_internal_secret || strlen(cfg->legacy_internal_secret) < 16U)
        return fail(error, 503, "service unavailable: SAU sidecar or HMAC secret not configured");
    if (cancel && atomic_load(cancel)) return fail(error, 503, "publication canceled");
    int status = vr_social_publish_check_root(cfg, error);
    if (status != 200) return status;
    char *video = NULL, *cover = NULL;
    mixed_target targets[TARGET_LIMIT] = {0};
    yyjson_doc *doc = yyjson_read(request_json, strlen(request_json), 0);
    yyjson_val *request = yyjson_doc_get_root(doc), *platforms = yyjson_obj_get(request, "platforms");
    size_t count = yyjson_arr_size(platforms);
    if (!count || count > TARGET_LIMIT) {
        status = fail(error, 500, "internal server error");
        goto done;
    }
    status = vr_social_publish_select_media(db, task, "video_final", yyjson_obj_get(request, "video_key"), &video, error);
    yyjson_val *cover_value = yyjson_obj_get(request, "cover_key");
    if (status == 200 && yyjson_is_str(cover_value))
        status = vr_social_publish_select_media(db, task, "cover_image", cover_value, &cover, error);
    if (status == 200) status = vr_social_publish_check_media(cfg, video, true, cancel, error);
    if (status != 200) goto done;

    vr_mixed_prepared_publish batch = {.task_id = task, .storage_root = cfg->storage_root,
        .video_key = video, .cover_key = cover, .fingerprint = fingerprint, .target_count = count};
    for (size_t i = 0U; i < count; ++i) {
        if (cancel && atomic_load(cancel)) {
            status = fail(error, 503, "publication canceled");
            goto done;
        }
        const char *platform = string(yyjson_arr_get(platforms, i));
        if (!platform) {
            status = fail(error, 500, "internal server error");
            goto done;
        }
        bool bili = strcmp(platform, "bilibili") == 0;
        mixed_target *target = &targets[i];
        yyjson_val *account = target_value(request, "account_ids", platform, "account_id");
        yyjson_val *meta = target_value(request, "platform_meta", platform, "meta");
        yyjson_val *options = target_value(request, "platform_options", platform, NULL);
        if (account && !vr_subtitle_uuid(yyjson_get_str(account), yyjson_get_len(account), target->account)) {
            status = fail(error, 400, "invalid input: invalid account UUID");
            goto done;
        }
        size_t bytes = 0U;
        if (options && !yyjson_is_obj(options)) {
            status = fail(error, 400, "invalid input: invalid platform options");
            goto done;
        }
        if (options) target->options = yyjson_val_write(options, 0, &bytes);
        else {
            target->options = malloc(sizeof("{}"));
            if (target->options) memcpy(target->options, "{}", sizeof("{}"));
        }
        if (!target->options) {
            status = fail(error, 500, "internal server error");
            goto done;
        }
        if (bytes > OPTIONS_LIMIT) {
            status = fail(error, 400, "invalid input: invalid platform options");
            goto done;
        }
        status = bili ? prepare_bili(db, cfg, task, video, cover, request, meta, options, target, cancel, error) :
                        prepare_social(db, cfg, task, platform, meta, target, cancel, error);
        if (status != 200) goto done;
        batch.targets[i] = (vr_mixed_prepared_target){.platform = platform,
            .account_id = *target->account ? target->account : NULL, .metadata_json = target->meta,
            .options_json = target->options, .bilibili = bili ? &target->bili : NULL};
    }
    status = vr_mixed_publish_prepared(db, &batch, cancel, response, error);
done:
    for (size_t i = 0U; i < TARGET_LIMIT; ++i) target_clear(&targets[i]);
    yyjson_doc_free(doc);
    free(video);
    free(cover);
    return status;
}
