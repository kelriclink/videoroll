#define _XOPEN_SOURCE 700
#include "social_publish_v1.h"
#include "videoroll/crypto.h"
#include "videoroll/download_reuse.h"
#include "videoroll/json.h"
#include "videoroll/publish_all_guard.h"
#include "videoroll/publish_prepared_admission.h"
#include "videoroll/social_accounts.h"
#include "videoroll/storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define JSON_LIMIT (2U * 1024U * 1024U)
#define KEY_LIMIT 1024U

static int fail(vr_error *error, int status, const char *message) {
    vr_error_set(error, status == 400 ? VR_ERROR_INVALID_ARGUMENT :
                        status == 404 ? VR_ERROR_NOT_FOUND :
                        status == 409 ? VR_ERROR_CONFLICT :
                        status >= 501 ? VR_ERROR_UNAVAILABLE : VR_ERROR_INTERNAL,
                 "%s%s", status == 400 ? "invalid input: " :
                           status == 404 ? "resource not found: " :
                           status == 409 ? "conflict: " : "", message);
    return status;
}

int vr_social_publish_check_root(const vr_config *cfg, vr_error *error) {
    if (!cfg->storage_root || !cfg->social_storage_root)
        return fail(error, 503, "SAU shared media root not configured");
    char *storage = realpath(cfg->storage_root, NULL);
    char *social = realpath(cfg->social_storage_root, NULL);
    int status = !storage || !social ? fail(error, 503, "SAU media root unavailable") :
        strcmp(storage, social) ? fail(error, 409, "SAU and V2 media roots are not identical") : 200;
    free(storage);
    free(social);
    return status;
}

static int check_account(const vr_config *cfg, const char *platform, const char *account,
                         const atomic_bool *cancel, vr_error *error) {
    char *body = NULL;
    unsigned int upstream = vr_social_accounts_get(cfg, platform, cancel, &body);
    if (cancel && atomic_load(cancel)) {
        free(body);
        return fail(error, 503, "publication canceled");
    }
    yyjson_doc *doc = upstream == 200U && body ? yyjson_read(body, strlen(body), 0) : NULL;
    free(body);
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return fail(error, 502, "upstream temporarily unavailable");
    }
    bool found = false;
    size_t i, n;
    yyjson_val *item;
    yyjson_arr_foreach(root, i, n, item) {
        if (yyjson_equals_str(yyjson_obj_get(item, "id"), account) &&
            yyjson_equals_str(yyjson_obj_get(item, "platform"), platform) &&
            yyjson_is_true(yyjson_obj_get(item, "is_active")) &&
            yyjson_equals_str(yyjson_obj_get(item, "check_state"), "valid")) {
            found = true;
            break;
        }
    }
    yyjson_doc_free(doc);
    return found ? 200 : fail(error, 409, "SAU account is not active, validated or matched to platform");
}

int vr_social_publish_select_media(vr_db_pool *db, const char *task, const char *kind,
                        yyjson_val *selection, char **key, vr_error *error) {
    *key = NULL;
    const char *selected = yyjson_get_str(selection);
    if (selection && !yyjson_is_null(selection) &&
        (!selected || strlen(selected) != yyjson_get_len(selection)))
        return fail(error, 400, "invalid storage key");
    if (selected && (yyjson_get_len(selection) > KEY_LIMIT ||
                     !vr_storage_key_valid(selected, yyjson_get_len(selection))))
        return fail(error, 400, "invalid storage key");
    const char *params[] = {task, kind, selected};
    vr_db_result *rows = NULL;
    int status = 500;
    if (!vr_db_query_params(db,
        "SELECT CASE WHEN octet_length(a.storage_key)<=1024 THEN a.storage_key END FROM assets a"
        " WHERE a.task_id=$1::uuid AND a.kind::text=$2 AND ($3::text IS NULL OR a.storage_key=$3)"
        " AND (a.storage_key NOT LIKE 'v2/%' OR EXISTS(SELECT 1 FROM storage_objects o"
        " WHERE o.storage_key=a.storage_key AND o.state='live'))"
        " ORDER BY a.created_at DESC,a.id DESC LIMIT 1", 3, params, &rows, error)) goto done;
    if (vr_db_result_rows(rows) == 0U) {
        char message[128];
        (void)snprintf(message, sizeof(message), "task %s asset missing for SAU publication", kind);
        status = fail(error, 404, message);
        goto done;
    }
    const char *value = vr_db_result_value(rows, 0, 0, NULL);
    if (!value) status = fail(error, 501, "publication media key exceeds supported size");
    else if (!vr_publish_task_media_key(task, value)) status = fail(error, 409, "SAU asset key does not match task");
    else if ((*key = strdup(value))) status = 200;
done:
    vr_db_result_free(rows);
    return status;
}

int vr_social_publish_check_media(const vr_config *cfg, const char *key, bool video,
                       const atomic_bool *cancel, vr_error *error) {
    if (cancel && atomic_load(cancel)) return fail(error, 503, "publication canceled");
    uint64_t size = 0;
    int fd = vr_storage_open_file(cfg->storage_root, key, &size, error);
    if (fd < 0 && error->code == VR_ERROR_INVALID_ARGUMENT)
        return fail(error, 400, "invalid storage path for SAU publication");
    if (fd < 0 || !size) {
        if (fd >= 0) (void)close(fd);
        return fail(error, 409, video ? "SAU selected video is empty or unavailable" :
                                       "SAU cover asset is unavailable");
    }
    int status = 200;
    int64_t duration = 0;
    if (video && (!cfg->ffprobe_binary || !vr_download_probe_duration_cancelable(
                   cfg->ffprobe_binary, fd, cancel, &duration, error)))
        status = cancel && atomic_load(cancel) ? fail(error, 503, "publication canceled") :
                                                fail(error, 502, "ffprobe cannot validate the rendered media");
    (void)close(fd);
    return status;
}

static char *canonical(const char *raw, vr_error *error) {
    vr_json_document *doc = NULL;
    size_t length = 0;
    char *output = NULL;
    if (raw && vr_json_parse(raw, strlen(raw), JSON_LIMIT, &doc, error) &&
        !vr_json_write_canonical(doc, JSON_LIMIT, &output, &length, error)) {
        free(output);
        output = NULL;
    }
    vr_json_document_free(doc);
    return output;
}

static int fingerprint(const vr_social_prepared_publish *x, yyjson_val *meta, yyjson_val *options,
                       char digest[65], vr_error *error) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    char *raw = NULL, *sorted = NULL;
    int status = 500;
    if (!root || !yyjson_mut_obj_add_str(doc, root, "account", x->account_id) ||
        !yyjson_mut_obj_add_str(doc, root, "platform", x->platform) ||
        !yyjson_mut_obj_add_str(doc, root, "video", x->video_key) ||
        !(x->cover_key ? yyjson_mut_obj_add_str(doc, root, "cover", x->cover_key) :
                        yyjson_mut_obj_add_null(doc, root, "cover")) ||
        !yyjson_mut_obj_add_val(doc, root, "meta", yyjson_val_mut_copy(doc, meta)) ||
        !yyjson_mut_obj_add_val(doc, root, "options", yyjson_is_null(options) || !options ?
                               yyjson_mut_obj(doc) : yyjson_val_mut_copy(doc, options))) goto done;
    yyjson_mut_doc_set_root(doc, root);
    raw = yyjson_mut_write(doc, 0, NULL);
    sorted = canonical(raw, error);
    if (!sorted) goto done;
    unsigned char hash[32];
    if (!vr_crypto_sha256((const unsigned char *)sorted, strlen(sorted), hash)) goto done;
    for (size_t i = 0; i < sizeof(hash); ++i) (void)snprintf(digest + i * 2U, 3U, "%02x", hash[i]);
    status = 200;
done:
    free(raw);
    free(sorted);
    yyjson_mut_doc_free(doc);
    return status;
}

int vr_social_publish_v1(vr_db_pool *db, const vr_config *cfg, const char *task,
    const char *platform, const char *account, yyjson_val *video, yyjson_val *cover,
    yyjson_val *meta, yyjson_val *options, const atomic_bool *cancel,
    char **response, vr_error *error) {
    if (cancel && atomic_load(cancel)) return fail(error, 503, "publication canceled");
    int status = vr_social_publish_check_root(cfg, error);
    if (status != 200) return status;
    status = check_account(cfg, platform, account, cancel, error);
    if (status != 200) return status;

    char *raw_meta = yyjson_val_write(meta, 0, NULL);
    char *raw_options = options && !yyjson_is_null(options) ? yyjson_val_write(options, 0, NULL) : strdup("{}");
    char *metadata = NULL, *opts = NULL, *video_key = NULL, *cover_key = NULL;
    char digest[65];
    status = 500;
    if (!raw_meta || !raw_options) goto done;
    if (!vr_publish_mixed_value_qualified(raw_meta, strlen(raw_meta)) ||
        !vr_publish_mixed_value_qualified(raw_options, strlen(raw_options))) {
        status = fail(error, 501, "SAU metadata or options cannot be fingerprinted safely");
        goto done;
    }
    metadata = canonical(raw_meta, error);
    opts = canonical(raw_options, error);
    if (!metadata || !opts) goto done;
    status = vr_publish_review_ensure_social_v1(db, cfg->storage_root, task, metadata, cancel, error);
    if (status != 200) goto done;
    status = vr_social_publish_select_media(db, task, "video_final", video, &video_key, error);
    if (status == 200 && yyjson_is_str(cover)) status = vr_social_publish_select_media(db, task, "cover_image", cover, &cover_key, error);
    if (status == 200) status = vr_social_publish_check_media(cfg, video_key, true, cancel, error);
    if (status == 200 && cover_key) status = vr_social_publish_check_media(cfg, cover_key, false, cancel, error);
    if (status != 200) goto done;
    const vr_social_prepared_publish request = {task, platform, account, video_key, cover_key,
                                                 metadata, opts, cfg->storage_root, digest};
    status = fingerprint(&request, meta, options, digest, error);
    if (status == 200) status = vr_social_publish_prepared(db, &request, cancel, response, error);
done:
    free(raw_meta);
    free(raw_options);
    free(metadata);
    free(opts);
    free(video_key);
    free(cover_key);
    return status;
}
