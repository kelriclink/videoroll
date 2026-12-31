#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "social_publish_v1.h"
#include "videoroll/publish_review.h"
#include "bilibili_direct_private.h"
#include "videoroll/publish_review_social_draft.h"
#include "publish_review_model_runtime_private.h"
#include "videoroll/bilibili_prepared_meta.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/publish_meta.h"
#include "videoroll/management.h"
#include "videoroll/settings_review.h"
#include "videoroll/storage.h"
#include "videoroll/task_read.h"

#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unicode/ucasemap.h>
#include <stdlib.h>
#include <string.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_REVIEW_SUBTITLE_MAX (64U * 1024U * 1024U)
#define VR_REVIEW_FINGERPRINT_JSON_MAX (128U * 1024U * 1024U)

static bool valid_utf8(const char *text, size_t length) {
    int32_t offset = 0;
    if (text == NULL || length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        UChar32 character;
        U8_NEXT((const uint8_t *)text, offset, (int32_t)length, character);
        if (character < 0) return false;
    }
    return true;
}

static bool line_all_numeric(const char *text, size_t length) {
    size_t offset = 0U;
    if (length == 0U) return false;
    while (offset < length) {
        UChar32 character;
        int32_t next = (int32_t)offset;
        U8_NEXT((const uint8_t *)text, next, (int32_t)length, character);
        /* Rust char::is_numeric uses Unicode Nd/Nl/No, not Numeric_Value.
         * Ideographs such as 一 and 十 have a numeric value but are letters;
         * removing those caption lines can hide blocked words from review. */
        const int8_t category = u_charType(character);
        if (category != U_DECIMAL_DIGIT_NUMBER && category != U_LETTER_NUMBER &&
            category != U_OTHER_NUMBER) return false;
        offset = (size_t)next;
    }
    return true;
}

static bool contains_arrow(const char *text, size_t length) {
    size_t offset;
    for (offset = 0U; offset + 3U <= length; ++offset) {
        if (text[offset] == '-' && text[offset + 1U] == '-' && text[offset + 2U] == '>')
            return true;
    }
    return false;
}

static size_t next_markup_byte(const char *line, size_t length, size_t start,
                               size_t *cursor, char byte) {
    if (*cursor < start) *cursor = start;
    while (*cursor < length && line[*cursor] != byte) ++*cursor;
    return *cursor;
}

static bool append_line_text(const char *line, size_t length, char *output,
                              size_t output_capacity, size_t *output_length) {
    size_t offset = 0U;
    size_t angle_end = 0U, brace_end = 0U, brace_start = 0U;
    while (offset < length) {
        const char byte = line[offset];
        if (byte == '\\' && offset + 1U < length &&
            (line[offset + 1U] == 'N' || line[offset + 1U] == 'n')) {
            if (*output_length >= output_capacity) return false;
            output[(*output_length)++] = ' ';
            offset += 2U;
            continue;
        }
        if (byte == '{' || byte == '<') {
            /* Each lookahead advances monotonically, even if thousands of
             * opening delimiters are unmatched on the same subtitle line. */
            const size_t start = offset + 1U;
            const size_t closing = byte == '<'
                ? next_markup_byte(line, length, start, &angle_end, '>')
                : next_markup_byte(line, length, start, &brace_end, '}');
            if (closing < length && (byte == '<' ? closing != start :
                next_markup_byte(line, length, start, &brace_start, '{') >= closing)) {
                offset = closing + 1U;
                continue;
            }
        }
        {
            UChar32 character;
            int32_t next = (int32_t)offset;
            U8_NEXT((const uint8_t *)line, next, (int32_t)length, character);
            if (character < 0) return false;
            const size_t width = (size_t)next - offset;
            if (width > output_capacity - *output_length) return false;
            memcpy(output + *output_length, line + offset, width);
            *output_length += width;
            offset = (size_t)next;
        }
    }
    return true;
}

static bool plain_subtitle(const char *raw, size_t raw_length, char **plain,
                           size_t *plain_length, vr_error *error) {
    size_t cursor = 0U;
    size_t filtered_length = 0U;
    size_t collapsed_length = 0U;
    char *filtered = NULL;
    bool pending_space = false;
    if (plain == NULL || plain_length == NULL || raw == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid subtitle input");
        return false;
    }
    *plain = NULL;
    *plain_length = 0U;
    if (!valid_utf8(raw, raw_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle UTF8 invalid");
        return false;
    }
    filtered = malloc(raw_length + 1U);
    if (filtered == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate subtitle review text");
        return false;
    }
    while (cursor + 3U <= raw_length &&
           (unsigned char)raw[cursor] == 0xefU &&
           (unsigned char)raw[cursor + 1U] == 0xbbU &&
           (unsigned char)raw[cursor + 2U] == 0xbfU) cursor += 3U;
    while (cursor < raw_length) {
        size_t end = cursor;
        size_t line_start;
        size_t line_length;
        size_t trimmed_start;
        size_t trimmed_length;
        while (end < raw_length && raw[end] != '\n') ++end;
        line_start = cursor;
        line_length = end - cursor;
        if (line_length != 0U && raw[line_start + line_length - 1U] == '\r') --line_length;
        if (!vr_management_trim_unicode_space(raw + line_start, line_length,
                                              &trimmed_start, &trimmed_length)) {
            free(filtered);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle UTF8 invalid");
            return false;
        }
        if (trimmed_length != 0U && !line_all_numeric(raw + line_start + trimmed_start,
                                                       trimmed_length) &&
            !contains_arrow(raw + line_start + trimmed_start, trimmed_length)) {
            if (!append_line_text(raw + line_start + trimmed_start, trimmed_length,
                                  filtered, raw_length, &filtered_length) ||
                filtered_length >= raw_length + 1U) {
                free(filtered);
                vr_error_set(error, VR_ERROR_INTERNAL, "subtitle normalization overflow");
                return false;
            }
            filtered[filtered_length++] = ' ';
        }
        if (end == raw_length) break;
        cursor = end + 1U;
    }
    cursor = 0U;
    while (cursor < filtered_length) {
        UChar32 character;
        int32_t next = (int32_t)cursor;
        U8_NEXT((const uint8_t *)filtered, next, (int32_t)filtered_length, character);
        if (character < 0) {
            free(filtered);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "subtitle UTF8 invalid");
            return false;
        }
        if (u_isUWhiteSpace(character)) {
            if (collapsed_length != 0U) pending_space = true;
        } else {
            const size_t width = (size_t)next - cursor;
            if (pending_space) filtered[collapsed_length++] = ' ';
            memmove(filtered + collapsed_length, filtered + cursor, width);
            collapsed_length += width;
            pending_space = false;
        }
        cursor = (size_t)next;
    }
    filtered[collapsed_length] = '\0';
    *plain = filtered;
    *plain_length = collapsed_length;
    return true;
}

static bool load_subtitle_tx(vr_db_pool *database,vr_db_transaction *tx,const char *storage_root,
                          const char *task_id, char **plain, size_t *plain_length,
                          vr_error *error) {
    static const char query[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid "
        "AND kind='subtitle_srt'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1";
    static const char locked_query[] =
        "SELECT storage_key FROM assets WHERE task_id=$1::uuid "
        "AND kind='subtitle_srt'::asset_kind ORDER BY created_at DESC,id DESC LIMIT 1 FOR SHARE";
    const size_t limit=tx?2U*1024U*1024U:VR_REVIEW_SUBTITLE_MAX;
    vr_db_result *row = NULL;
    char *raw = NULL;
    size_t raw_length = 0U;
    bool succeeded = false;
    *plain = NULL;
    *plain_length = 0U;
    const char *const params[]={task_id};
    if (!(tx?vr_db_transaction_query(tx,locked_query,1,params,&row,error):
          vr_db_query_params(database,query,1,params,&row,error)))return false;
    if (vr_db_result_rows(row) == 0U || vr_db_result_is_null(row, 0U, 0U)) {
        vr_db_result_free(row);
        *plain = calloc(1U, 1U);
        if (*plain == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate subtitle review text");
            return false;
        }
        return true;
    }
    {
        const char *key = vr_db_result_value(row, 0U, 0U, NULL);
        if (key == NULL || !vr_storage_read_file(storage_root, key,
                limit + 1U, &raw, &raw_length, error)) {
            vr_db_result_free(row);
            if (error != NULL && error->code == VR_ERROR_INVALID_ARGUMENT &&
                strstr(error->message, "read budget") != NULL)
                vr_error_set(error, tx?VR_ERROR_UNAVAILABLE:VR_ERROR_INVALID_ARGUMENT, tx?"deterministic review subtitle exceeds migration budget":"subtitle too large for AI review");
            else if (error != NULL && error->code == VR_ERROR_NOT_FOUND)
                vr_error_set(error, VR_ERROR_INTERNAL, "subtitle storage file is unavailable");
            return false;
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (raw_length > limit) {
        free(raw);
        vr_error_set(error, tx?VR_ERROR_UNAVAILABLE:VR_ERROR_INVALID_ARGUMENT, tx?"deterministic review subtitle exceeds migration budget":"subtitle too large for AI review");
        return false;
    }
    succeeded = plain_subtitle(raw, raw_length, plain, plain_length, error);
    free(raw);
    return succeeded;
}

static bool review_fingerprint(const char *meta_json, size_t meta_length,
                               const char *settings_json, size_t settings_length,
                               const char *subtitle, size_t subtitle_length,
                               char fingerprint[65], vr_error *error) {
    static const char empty_object[] = "{}";
    vr_json_document *meta = NULL;
    vr_json_document *settings = NULL;
    vr_json_document *object = NULL;
    vr_json_document *serialized_document = NULL;
    vr_json_value rules;
    char *compact = NULL;
    size_t compact_length = 0U;
    char *canonical = NULL;
    size_t canonical_length = 0U;
    unsigned char digest[32];
    static const char hex[] = "0123456789abcdef";
    size_t index;
    bool okay = false;
    memset(digest, 0, sizeof(digest));
    if (!vr_json_parse(meta_json, meta_length, VR_REVIEW_FINGERPRINT_JSON_MAX,
                       &meta, error) || !vr_json_root_is_object(meta) ||
        !vr_json_parse(settings_json, settings_length, 4U * 1024U * 1024U,
                       &settings, error) || !vr_json_root_is_object(settings) ||
        !vr_json_parse(empty_object, sizeof(empty_object) - 1U, 16U,
                       &object, error)) goto done;
    rules = vr_json_root_value(settings);
    if (!vr_json_object_set_i64(object, "revision", 3, error) ||
        !vr_json_object_copy_value(object, "meta", meta, vr_json_root_value(meta), error) ||
        !vr_json_object_copy_value(object, "rules", settings, rules, error) ||
        !vr_json_object_set_string(object, "subtitle", subtitle, subtitle_length, error) ||
        !vr_json_write(object, &compact, &compact_length, error) ||
        !vr_json_parse(compact, compact_length, VR_REVIEW_FINGERPRINT_JSON_MAX,
                       &serialized_document, error) ||
        !vr_json_write_canonical(serialized_document, VR_REVIEW_FINGERPRINT_JSON_MAX,
                                 &canonical, &canonical_length, error) ||
        !vr_crypto_sha256((const unsigned char *)canonical, canonical_length, digest)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INTERNAL, "review fingerprint failed");
        goto done;
    }
    for (index = 0U; index < sizeof(digest); ++index) {
        fingerprint[index * 2U] = hex[digest[index] >> 4U];
        fingerprint[index * 2U + 1U] = hex[digest[index] & 0x0fU];
    }
    fingerprint[64] = '\0';
    okay = true;
done:
    vr_json_document_free(meta);
    vr_json_document_free(settings);
    vr_json_document_free(object);
    vr_json_document_free(serialized_document);
    free(compact);
    free(canonical);
    vr_crypto_clear(digest, sizeof(digest));
    return okay;
}

static bool default_review_json(bool enabled, char **response,
                                size_t *response_length, vr_error *error) {
    static const char empty_object[] = "{}";
    vr_json_document *document = NULL;
    bool okay;
    if (!vr_json_parse(empty_object, sizeof(empty_object) - 1U, 16U, &document, error))
        return false;
    okay = vr_json_object_set_bool(document, "enabled", enabled, error) &&
           vr_json_object_set_bool(document, "checked", false, error) &&
           vr_json_object_set_null(document, "ok", error) &&
           vr_json_object_set_null(document, "reason", error) &&
           vr_json_object_set_string_array(document, "matched_blocked_words", NULL, NULL, 0U, error) &&
           vr_json_object_set_null(document, "review_mode", error) &&
           vr_json_object_set_string_array(document, "risk_tags", NULL, NULL, 0U, error) &&
           vr_json_object_set_null(document, "title", error) &&
           vr_json_object_set_null(document, "summary", error) &&
           vr_json_object_set_i64(document, "subtitle_chars", 0, error) &&
           vr_json_object_set_null(document, "checked_at", error) &&
           vr_json_write(document, response, response_length, error);
    vr_json_document_free(document);
    return okay;
}

static int error_status(const vr_error *error) {
    if (error == NULL) return 500;
    switch (error->code) {
        case VR_ERROR_INVALID_ARGUMENT: return 400;
        case VR_ERROR_NOT_FOUND: return 404;
        case VR_ERROR_CONFLICT: return 409;
        case VR_ERROR_UNAVAILABLE: return 502;
        default: return 500;
    }
}

int vr_publish_review_read(vr_db_pool *database, const char *storage_root,
                           const char *task_id, char **response,
                           size_t *response_length, vr_error *error) {
    static const char task_sql[] = "SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)";
    static const char saved_sql[] =
        "SELECT fingerprint,result::text FROM vr2_publish_reviews WHERE task_id=$1::uuid";
    vr_db_result *row = NULL;
    vr_json_document *settings = NULL;
    vr_json_document *saved_result = NULL;
    vr_json_payload meta = {0};
    char *settings_json = NULL;
    size_t settings_length = 0U;
    char *subtitle = NULL;
    size_t subtitle_length = 0U;
    char fingerprint[65];
    char *saved_fingerprint = NULL;
    char *result_json = NULL;
    bool enabled = true;
    bool have_saved = false;
    int result_code = 500;
    if (response != NULL) *response = NULL;
    if (response_length != NULL) *response_length = 0U;
    if (database == NULL || storage_root == NULL || task_id == NULL ||
        response == NULL || response_length == NULL || error == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish review lookup");
        return 400;
    }
    vr_error_clear(error);
    if (!vr_db_query_params(database, task_sql, 1,
                            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U || vr_db_result_is_null(row, 0U, 0U)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "task visibility query returned no row");
        goto done;
    }
    if (strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") != 0) {
        vr_db_result_free(row);
        row = NULL;
        vr_error_set(error, VR_ERROR_NOT_FOUND, "task not found");
        result_code = 404;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_settings_review_json(database, &settings_json, &settings_length, error) ||
        !vr_json_parse(settings_json, settings_length, 4U * 1024U * 1024U,
                       &settings, error)) goto done;
    (void)vr_json_object_bool(settings, "enabled", &enabled);
    if (!vr_db_query_params(database, saved_sql, 1,
                            (const char *const[]){task_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 0U && !vr_db_result_is_null(row, 0U, 0U) &&
        !vr_db_result_is_null(row, 0U, 1U)) {
        size_t fingerprint_length = 0U;
        size_t result_length = 0U;
        const char *fingerprint_value = vr_db_result_value(row, 0U, 0U, &fingerprint_length);
        const char *result_value = vr_db_result_value(row, 0U, 1U, &result_length);
        if (fingerprint_value != NULL && result_value != NULL) {
            saved_fingerprint = malloc(fingerprint_length + 1U);
            result_json = malloc(result_length + 1U);
            if (saved_fingerprint == NULL || result_json == NULL) {
                vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate saved review");
                goto done;
            }
            memcpy(saved_fingerprint, fingerprint_value, fingerprint_length);
            saved_fingerprint[fingerprint_length] = '\0';
            memcpy(result_json, result_value, result_length);
            result_json[result_length] = '\0';
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (saved_fingerprint != NULL && result_json != NULL && strlen(saved_fingerprint) == 64U) {
        const vr_task_read_status meta_status = vr_task_publish_meta_json(
            database, storage_root, task_id, &meta, error);
        if (meta_status == VR_TASK_READ_ERROR) goto done;
        if (meta_status == VR_TASK_READ_OK) {
            if (!load_subtitle_tx(database,NULL, storage_root, task_id,
                               &subtitle, &subtitle_length, error) ||
                !review_fingerprint(meta.data, meta.length, settings_json, settings_length,
                                    subtitle, subtitle_length, fingerprint, error)) goto done;
            if (strcmp(saved_fingerprint, fingerprint) == 0 &&
                vr_json_parse(result_json, strlen(result_json), 4U * 1024U * 1024U,
                              &saved_result, error) && vr_json_root_is_object(saved_result) &&
                vr_json_object_set_bool(saved_result, "enabled", enabled, error) &&
                vr_json_write(saved_result, response, response_length, error)) {
                have_saved = true;
            } else if (error->code != VR_ERROR_NONE) {
                goto done;
            }
        }
    }
    if (!have_saved && !default_review_json(enabled, response, response_length, error)) goto done;
    result_code = 200;
done:
    vr_db_result_free(row);
    vr_json_payload_clear(&meta);
    vr_json_document_free(settings);
    vr_json_document_free(saved_result);
    free(settings_json);
    free(saved_fingerprint);
    free(result_json);
    free(subtitle);
    if (result_code != 200) {
        free(*response);
        *response = NULL;
        *response_length = 0U;
        if (result_code == 500) result_code = error_status(error);
    }
    return result_code;
}

/* Deterministic force-review only. No provider resolution, credential or
 * model invocation. A valid model-required request is held, not approved. */
#define RUN_REVIEW_BODY_MAX (2U*1024U*1024U)
static bool run_depth(const char *s,size_t n){
    unsigned depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;i++){char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;else if(c=='{'||c=='['){if(++depth>127)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}}
    return !quote&&!depth;
}

/* The original review fingerprint hashes serde_json Value metadata. Until
 * floating point serialization is qualified, never persist a possibly
 * aliased negative fingerprint. Scan raw input before writing/canonicalizing
 * any parsed value: a parser can collapse lexical -0 to integer zero.
 * Valid JSON syntax has already been checked by the caller. */
static bool run_numeric_exact(const char *s,size_t n){
    bool quote=false,escape=false;
    for(size_t i=0;i<n;i++){
        char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;continue;}
        if(c=='"'){quote=true;continue;}
        if(c!='-'&&(c<'0'||c>'9'))continue;
        bool negative=c=='-';
        if(negative){if(++i==n)return false;}
        size_t first=i;uint64_t value=0;
        uint64_t max=negative?(uint64_t)INT64_MAX+1U:UINT64_MAX;
        for(;i<n&&s[i]>='0'&&s[i]<='9';i++){
            unsigned digit=(unsigned)(s[i]-'0');
            if(value>(max-digit)/10U)return false;
            value=value*10U+digit;
        }
        if(i==first||(negative&&value==0)||
           (i<n&&(s[i]=='.'||s[i]=='e'||s[i]=='E')))return false;
        --i;
    }
    return true;
}
static bool run_exec(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_error *err){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,err);vr_db_result_free(r);return ok;
}
static int run_fail(vr_error *e,int status,const char *text){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:
        status==501?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",text);return status;
}
static bool run_read_meta(vr_db_transaction *tx,const char *root,const char *task,char **out,size_t *len,vr_error *e){
    char key[64];snprintf(key,sizeof(key),"meta/%s/publish_meta.json",task);
    *out=NULL;*len=0;vr_json_document *doc=NULL;
    if(vr_storage_read_file(root,key,65536U,out,len,e)){
        if(!run_depth(*out,*len)||!vr_json_parse(*out,*len,65536U,&doc,e)){
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"original publish metadata corrupt");return false;}
        bool object=vr_json_root_is_object(doc);vr_json_document_free(doc);
        if(!object){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"original publish metadata is not an object");return false;}
        return true;
    }
    if(e->code!=VR_ERROR_NOT_FOUND){
        if(e->code==VR_ERROR_INVALID_ARGUMENT&&strstr(e->message,"read budget"))
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"publish metadata exceeds read budget");
        return false;}
    vr_error_clear(e);vr_db_result *r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(value_json::text)<=65536 THEN value_json::text END FROM vr2_publish_meta WHERE task_id=$1::uuid",1,&task,&r,e))return false;
    bool ok=true;
    if(vr_db_result_rows(r)){
        const char *p=vr_db_result_value(r,0,0,len);
        if(!p||!(*out=malloc(*len+1U)))ok=false;
        else{memcpy(*out,p,*len);(*out)[*len]=0;}
    }
    vr_db_result_free(r);return ok;
}
static bool run_trim(const vr_json_document *doc,const char *field,const char **s,size_t *n){
    vr_json_value v=vr_json_object_get_value(doc,vr_json_root_value(doc),field);
    if(!vr_json_value_is_string(doc,v,s,n)){*s="";*n=0;}
    size_t start=0,trim=0;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&trim))return false;
    *s+=start;*n=trim;return true;
}
/* Rust settings::effective -> providers::selected_model -> resolve.
 * Prove only a deterministic local selection/catalog rejection. Never export
 * provider credentials, URL or secret values; never call a model. A valid
 * selection remains held without the independently qualified transport. */
#define REVIEW_LOCAL_VALUE_SAFE(v) "current_setting('server_encoding')='UTF8' AND current_setting('client_encoding')='UTF8' AND " v " IS NOT NULL" \
    " AND octet_length(" v "::text)<=2097152" \
    " AND NOT jsonb_path_exists(" v ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " AND NOT jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')" \
    " AND NOT jsonb_path_exists(" v ",'lax $.**.\"$serde_json::private::RawValue\"')"
/* Rust parse_positive accepts canonical integer JSON numbers and strings
 * plus additional lexical spellings. Qualify only 1..2^53-1 canonical
 * positive decimal syntax; return SQL NULL for all other spellings.
 * The selected model only; never select a provider key or URL. */
#define REVIEW_LOCAL_POSITIVE(v,k) "CASE WHEN jsonb_typeof(" v "->'" k "') IN ('number','string')" \
    " AND (" v "->>'" k "') COLLATE \"C\" ~ '^[1-9][0-9]{0,15}$'" \
    " AND (length(" v "->>'" k "')<16 OR (" v "->>'" k "') COLLATE \"C\"<='9007199254740991')" \
    " THEN (" v "->>'" k "')::bigint END"
static int review_local_provider_failure(vr_db_transaction *tx,bool *missing,vr_error *err){
    vr_db_result *r=NULL;vr_json_document *d=NULL,*global=NULL;char *provider=NULL,*model=NULL;
    const char *p="",*m="";size_t pn=0,mn=0,n=0;
    int status=500;*missing=false;
    static const char profile_sql[]=
        "WITH raw AS MATERIALIZED (SELECT CASE WHEN EXISTS(SELECT 1 FROM app_settings WHERE key='subtitle.auto_profile')"
        " THEN (SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile') ELSE '{}'::jsonb END j),"
        " v AS MATERIALIZED (SELECT CASE WHEN " REVIEW_LOCAL_VALUE_SAFE("j") " THEN j ELSE NULL END j FROM raw)"
        " SELECT CASE WHEN j IS NOT NULL AND COALESCE(octet_length(j->>'translate_model_provider_id'),0)<=4096"
        " AND COALESCE(octet_length(j->>'translate_model_id'),0)<=4096 THEN jsonb_build_object("
        " 'translate_model_provider_id',CASE WHEN jsonb_typeof(j->'translate_model_provider_id')='string' THEN j->'translate_model_provider_id' END,"
        " 'translate_model_id',CASE WHEN jsonb_typeof(j->'translate_model_id')='string' THEN j->'translate_model_id' END)::text END FROM v";
    if(!vr_db_transaction_query(tx,profile_sql,0,NULL,&r,err)||vr_db_result_rows(r)!=1U)goto done;
    const char *raw=vr_db_result_value(r,0,0,&n);
    if(!raw||n>16384U){status=run_fail(err,501,"publication review model selection outside qualified bounds");goto done;}
    if(!vr_json_parse(raw,n,16384U,&d,err)||!run_trim(d,"translate_model_provider_id",&p,&pn)||
       !run_trim(d,"translate_model_id",&m,&mn)||memchr(p,0,pn)||memchr(m,0,mn))goto done;
    /* from_model reads the first explicit arguments; providers::resolve
     * independently calls settings::effective a second time. Under the
     * ordinary read-committed transaction, do not collapse or assume equal
     * snapshots when concurrent profile edits change inheritance. */
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,profile_sql,0,NULL,&r,err)||vr_db_result_rows(r)!=1U)goto done;
    raw=vr_db_result_value(r,0,0,&n);
    if(!raw||n>16384U){status=run_fail(err,501,"publication review global model selection outside qualified bounds");goto done;}
    const char *gp="",*gm="";size_t gpn=0,gmn=0;
    if(!vr_json_parse(raw,n,16384U,&global,err)||
       !run_trim(global,"translate_model_provider_id",&gp,&gpn)||
       !run_trim(global,"translate_model_id",&gm,&gmn)||memchr(gp,0,gpn)||memchr(gm,0,gmn))goto done;
    bool inherited=!pn||(pn==6U&&!memcmp(p,"legacy",6));
    if(inherited){p=gp;pn=gpn;}
    if(inherited||(!mn&&pn==gpn&&!memcmp(p,gp,pn))){m=gm;mn=gmn;}
    if(!pn||!mn||(pn==6U&&!memcmp(p,"legacy",6))||(pn==15U&&!memcmp(p,"index_translate",15))){
        *missing=true;status=200;goto done;
    }
    provider=strndup(p,pn);model=strndup(m,mn);if(!provider||!model)goto done;
    vr_db_result_free(r);r=NULL;
    /* Preserve Rust's first matching provider, not any later duplicate.
     * Non-array catalogs/models are the original empty/missing selection.
     * No returned catalog value contains sensitive data. */
    static const char catalog_sql[]=
        "WITH raw AS MATERIALIZED (SELECT CASE WHEN EXISTS(SELECT 1 FROM app_settings WHERE key='subtitle.model_providers')"
        " THEN (SELECT value_json FROM app_settings WHERE key='subtitle.model_providers') ELSE '{}'::jsonb END j),"
        " safe AS MATERIALIZED (SELECT CASE WHEN " REVIEW_LOCAL_VALUE_SAFE("j") " THEN j ELSE NULL END j FROM raw),"
        " cat AS MATERIALIZED (SELECT CASE WHEN j IS NULL THEN NULL WHEN jsonb_typeof(j->'providers')='array'"
        " THEN j->'providers' ELSE '[]'::jsonb END a FROM safe),"
        " first_provider AS MATERIALIZED (SELECT p.j FROM cat CROSS JOIN LATERAL jsonb_array_elements("
        " CASE WHEN jsonb_array_length(cat.a)<=200 THEN cat.a ELSE '[]'::jsonb END) WITH ORDINALITY p(j,n)"
        " WHERE jsonb_typeof(p.j->'id')='string' AND (p.j->>'id') COLLATE \"C\"=$1::text COLLATE \"C\" ORDER BY p.n LIMIT 1),"
        " models AS MATERIALIZED (SELECT CASE WHEN jsonb_typeof(j->'models')='array' THEN j->'models' ELSE '[]'::jsonb END a FROM first_provider),"
        " first_model AS MATERIALIZED (SELECT v.j FROM models CROSS JOIN LATERAL jsonb_array_elements("
        " CASE WHEN jsonb_array_length(models.a)<=10000 THEN models.a ELSE '[]'::jsonb END) WITH ORDINALITY v(j,n)"
        " WHERE jsonb_typeof(v.j->'id')='string' AND (v.j->>'id') COLLATE \"C\"=$2::text COLLATE \"C\" ORDER BY v.n LIMIT 1),"
        " token_bounds AS MATERIALIZED (SELECT " REVIEW_LOCAL_POSITIVE("j","context_window") " ctx,"
        REVIEW_LOCAL_POSITIVE("j","max_output_tokens") " output FROM first_model)"
        " SELECT CASE WHEN cat.a IS NULL THEN NULL WHEN jsonb_array_length(cat.a)>200 THEN true WHEN NOT EXISTS(SELECT 1 FROM first_provider) THEN true"
        " WHEN EXISTS(SELECT 1 FROM models WHERE jsonb_array_length(a)>10000) THEN NULL"
        " WHEN NOT EXISTS(SELECT 1 FROM first_model) THEN true"
        /* Original resolve rejects missing/nonstring base URL and unsupported
         * string API type before credential decode. Missing/nonstring API type
         * inherits openai. Never export the base URL or any key. */
        " WHEN EXISTS(SELECT 1 FROM first_provider WHERE jsonb_typeof(j->'base_url') IS DISTINCT FROM 'string'"
        " OR (jsonb_typeof(j->'api_type')='string' AND (j->>'api_type') COLLATE \"C\" NOT IN ('openai','cerebras'))) THEN true"
        /* Original max_output>=context rejects in resolve. Even if earlier
         * credential resolution fails, a proven ctx<6144 can never satisfy
         * from_model's minimum 4096+1024+1024 budget, irrespective of titles,
         * rules or subtitles. All uncertain token shapes remain held. */
        " WHEN EXISTS(SELECT 1 FROM token_bounds WHERE ctx IS NOT NULL AND"
        " (ctx<6144 OR (output IS NOT NULL AND output>=ctx))) THEN true ELSE false END FROM cat";
    if(!vr_db_transaction_query(tx,catalog_sql,2,(const char *const[]){provider,model},&r,err)||vr_db_result_rows(r)!=1U)goto done;
    const char *flag=vr_db_result_value(r,0,0,NULL);
    if(!flag){status=run_fail(err,501,"publication review provider catalog outside qualified bounds");goto done;}
    if(strcmp(flag,"t")&&strcmp(flag,"f"))goto done;
    *missing=!strcmp(flag,"t");status=200;
done:
    vr_db_result_free(r);vr_json_document_free(d);vr_json_document_free(global);free(provider);free(model);
    return status;
}
#undef REVIEW_LOCAL_POSITIVE
#undef REVIEW_LOCAL_VALUE_SAFE
static bool run_chars(const char *s,size_t n,size_t *count){
    int32_t i=0;*count=0;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;++*count;}
    return true;
}
static char *run_limited(const char *s,size_t n,size_t limit){
    size_t count=0;if(!run_chars(s,n,&count))return NULL;
    if(count<=limit)return strndup(s,n);
    int32_t i=0;for(size_t k=0;k<limit-1U;k++){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return NULL;}
    char *out=malloc((size_t)i+4U);if(!out)return NULL;
    memcpy(out,s,(size_t)i);memcpy(out+i,"…",4U);return out;
}
static char *run_lower(UCaseMap *map,const char *s,size_t n,size_t *len){
    if(n>INT32_MAX-1U)return NULL;
    UErrorCode e=U_ZERO_ERROR;
    int32_t need=ucasemap_utf8ToLower(map,NULL,0,s,(int32_t)n,&e);
    if((U_FAILURE(e)&&e!=U_BUFFER_OVERFLOW_ERROR)||need<0||need==INT32_MAX)return NULL;
    char *p=malloc((size_t)need+1U);if(!p)return NULL;e=U_ZERO_ERROR;
    int32_t actual=ucasemap_utf8ToLower(map,p,need+1,s,(int32_t)n,&e);
    if(U_FAILURE(e)||actual!=need){free(p);return NULL;}p[need]=0;*len=(size_t)need;return p;
}
static bool run_time(char out[64]){
    struct timespec ts;struct tm tm;
    if(clock_gettime(CLOCK_REALTIME,&ts)||!gmtime_r(&ts.tv_sec,&tm))return false;
    size_t k=strftime(out,64,"%Y-%m-%dT%H:%M:%S",&tm);
    if(!k)return false;
    if(ts.tv_nsec==0)snprintf(out+k,64-k,"+00:00");
    else if(ts.tv_nsec%1000000==0)snprintf(out+k,64-k,".%03ld+00:00",ts.tv_nsec/1000000);
    else if(ts.tv_nsec%1000==0)snprintf(out+k,64-k,".%06ld+00:00",ts.tv_nsec/1000);
    else snprintf(out+k,64-k,".%09ld+00:00",ts.tv_nsec);
    return true;
}
/* Cache is selected only after enabled+fresh exact fingerprint. A malformed
 * stored decision can never masquerade as disabled or approved. */
static int cached_review(vr_db_transaction *tx,const char *task,const char *fp,
    char **response,vr_error *err){
    static const char sql[]="SELECT fingerprint,CASE WHEN octet_length(result::text)<=4194304"
      " AND NOT jsonb_path_exists(result,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
      " AND NOT jsonb_path_exists(result,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
      " THEN result::text END,approved::text FROM vr2_publish_reviews WHERE task_id=$1::uuid";
    vr_db_result *r=NULL;vr_json_document *doc=NULL;int status=500;
    if(!vr_db_transaction_query(tx,sql,1,&task,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=200;goto done;}
    if(vr_db_result_rows(r)!=1)goto done;
    size_t fn=0,n=0;const char *saved=vr_db_result_value(r,0,0,&fn),*json=vr_db_result_value(r,0,1,&n);
    if(!saved||!json||n>4U*1024U*1024U){status=run_fail(err,501,"saved publication review exceeds qualified bounds");goto done;}
    if(!vr_json_parse(json,n,4U*1024U*1024U,&doc,err))goto done;
    if(fn!=64U||memcmp(saved,fp,64U)){status=200;goto done;}
    const char *mode=NULL;size_t mode_n=0;
    if(vr_json_object_string(doc,"review_mode",&mode,&mode_n)&&mode_n==14U&&!memcmp(mode,"config_missing",14U)){
        /* Original explicitly retries unavailable configurations even if
         * inputs and review settings have not changed. */
        status=200;goto done;
    }
    bool enabled=false,ok=false,checked=false;
    if(!vr_json_root_is_object(doc)||!vr_json_object_bool(doc,"enabled",&enabled)||!enabled||
       !vr_json_object_bool(doc,"checked",&checked)||!checked||!vr_json_object_bool(doc,"ok",&ok)||
       !mode||!((mode_n==2U&&!memcmp(mode,"ai",2))||
                (mode_n==13U&&!memcmp(mode,"blocked_words",13))||
                (mode_n==13U&&!memcmp(mode,"input_missing",13)))||
       (ok&&(mode_n!=2U||memcmp(mode,"ai",2)))){
        status=run_fail(err,501,"saved publication review decision is not qualified");goto done;
    }
    if(ok){
        /* Conservative malformed-cache hold: ordinary Rust review writes
         * the same approval column and complete actual batch receipt. No
         * inconsistent/corrupt saved object may become admission proof. */
        const char *approved_col=vr_db_result_value(r,0,2,NULL),*reason=NULL,*checked_at=NULL;
        size_t reason_n=0,checked_n=0;uint64_t total=0,completed=0;
        vr_json_value root=vr_json_root_value(doc),risks=vr_json_object_get_value(doc,root,"risk_tags");
        if(!approved_col||strcmp(approved_col,"true")||
           !vr_json_object_string(doc,"reason",&reason,&reason_n)||
           !vr_json_object_string(doc,"checked_at",&checked_at,&checked_n)||!checked_n||
           !vr_json_value_u64(doc,vr_json_object_get_value(doc,root,"batches_total"),&total)||!total||
           !vr_json_value_u64(doc,vr_json_object_get_value(doc,root,"batches_checked"),&completed)||completed!=total||
           !vr_json_value_is_array(doc,risks)||vr_json_value_size(doc,risks)>20U){
            status=run_fail(err,501,"saved publication approval receipt is not qualified");goto done;
        }
        for(size_t i=0;i<vr_json_value_size(doc,risks);i++){
            const char *tag=NULL;size_t tag_n=0;
            if(!vr_json_value_is_string(doc,vr_json_array_get_value(doc,risks,i),&tag,&tag_n)){
                status=run_fail(err,501,"saved publication approval receipt is not qualified");goto done;
            }
        }
    }
    *response=malloc(n+1U);if(!*response)goto done;
    memcpy(*response,json,n);(*response)[n]=0;status=200;
done:
    vr_json_document_free(doc);vr_db_result_free(r);return status;
}

int vr_publish_review_social_snapshot_draft(const char *snapshot,char **canonical,vr_error *err){
    if(!canonical)return run_fail(err,500,"internal server error");
    *canonical=NULL;size_t n=snapshot?strlen(snapshot):0U,canonical_n=0;vr_json_document *value=NULL;
    bool ok=n&&n<=65536U&&run_depth(snapshot,n)&&run_numeric_exact(snapshot,n)&&
       vr_json_parse(snapshot,n,65536U,&value,err)&&vr_json_root_is_object(value)&&
       vr_json_value_size(value,vr_json_root_value(value))>0U&&
       vr_json_write_canonical(value,65536U,canonical,&canonical_n,err)&&*canonical&&canonical_n<=65536U;
    vr_json_document_free(value);
    if(!ok){free(*canonical);*canonical=NULL;return run_fail(err,501,"canonical social publication review snapshot not qualified");}
    return 200;
}

typedef enum {REVIEW_TRUST_NONE,REVIEW_TRUST_FORCE,REVIEW_TRUST_DIRECT,REVIEW_TRUST_SOCIAL,
              REVIEW_V1,REVIEW_V1_SOCIAL} review_trust_mode;
bool vr_review_trusted_binding_allowed(const vr_review_trusted_authority *authority){
#if defined(VR_WITH_PUBLISH_REVIEW_TRUSTED_BINDING) && VR_WITH_PUBLISH_REVIEW_TRUSTED_BINDING == 1
    return vr_review_trusted_authority_is_valid(authority);
#else
    (void)authority;return false;
#endif
}
static bool review_trusted_task(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;++i){
        unsigned char c=(unsigned char)s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    }
    return true;
}
static int review_impl(vr_db_pool *db,const char *root,const char *task,const char *body,size_t length,
    const char *typed_snapshot,bool force,const vr_review_fixture_context *social_fixture,const atomic_bool *cancel,
    vr_review_transport transport,void *transport_context,review_trust_mode trust,const vr_review_trusted_authority *authority,
    char **response,bool *plain_error,vr_error *err){
    int status=500;*response=NULL;*plain_error=false;vr_error_clear(err);
    /* Before body, DB, storage or provider. Caller callback/context cannot
     * authorize review; fixture path retains its separate proof. */
    const bool configured=trust==REVIEW_V1||trust==REVIEW_V1_SOCIAL;
    const bool trusted=trust!=REVIEW_TRUST_NONE&&!configured;
    if(trusted){
        if(!vr_review_trusted_binding_allowed(authority)||!review_trusted_task(task)||!db||!root||!cancel||
           transport||transport_context||social_fixture||force!=(trust==REVIEW_TRUST_FORCE)||
           (trust!=REVIEW_TRUST_FORCE&&trust!=REVIEW_TRUST_DIRECT&&trust!=REVIEW_TRUST_SOCIAL))
            return run_fail(err,501,"publication review trusted authority not qualified");
        if(atomic_load(cancel))return run_fail(err,503,"review canceled");
    }else if(authority||(!social_fixture&&(transport||transport_context)))
        return run_fail(err,501,"publication review transport authority not qualified");
#if !defined(VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT) || VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT != 1
    if(transport)return run_fail(err,501,"AI publication review transport is not enabled");
#endif
    vr_json_document *input=NULL,*meta_doc=NULL,*settings=NULL,*result=NULL,*model_doc=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;
    char *saved=NULL,*provided=NULL,*meta=NULL,*cfg=NULL,*sub=NULL,*title=NULL,*summary=NULL,*reason=NULL,*model_report=NULL,*lower[3]={NULL};
    size_t saved_n=0,provided_n=0,cfg_n=0,sub_n=0,chars=0,n[3]={0},ln[3]={0};
    const char *text[3]={NULL},*matches[300];size_t match_n[300],matched=0;
    UCaseMap *map=NULL;char fp[65],now[64];bool enabled=true,approved=false,missing=false;
    const char *mode=NULL,*risk=NULL;
    if(force){
        if(!body||!length||length>RUN_REVIEW_BODY_MAX||!run_depth(body,length)||
           !vr_json_parse(body,length,RUN_REVIEW_BODY_MAX,&input,err)){
            *plain_error=true;status=run_fail(err,400,"Failed to parse the request body as JSON");goto done;}
    }else if(social_fixture||trust==REVIEW_TRUST_SOCIAL||trust==REVIEW_V1_SOCIAL){
        /* Rust review(meta,force=false) accepts original social Value:
         * no Bilibili ArchiveMeta defaults/aliasing or field deletion. The
         * entire canonical Value, not only title/desc, is fingerprinted. */
        status=vr_publish_review_social_snapshot_draft(typed_snapshot,&meta,err);
        if(status!=200)goto done;
        status=500;
    }else{
        if(!typed_snapshot||!strlen(typed_snapshot)){status=run_fail(err,501,"typed publication review snapshot is not qualified");goto done;}
        status=vr_bili_prepared_meta(typed_snapshot,strlen(typed_snapshot),&meta,err);
        if(status!=200)goto done;
        if(strcmp(typed_snapshot,meta)){status=run_fail(err,501,"typed publication review snapshot is not canonical");goto done;}
        status=500;
    }
    if(cancel&&atomic_load(cancel))goto done;
    if(!vr_db_transaction_begin(db,&tx,err)||
       !run_exec(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,err)||
       !run_exec(tx,"SELECT pg_advisory_xact_lock(hashtextextended('vr2.publish.review.settings',0))",0,NULL,err))goto done;
    if(force){
        if(!vr_db_transaction_query(tx,"SELECT id FROM tasks t WHERE id=$1::uuid AND (runtime_owner='rust' OR EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.task_id=t.id)) FOR UPDATE",1,&task,&row,err))goto done;
        if(!vr_db_result_rows(row)){status=run_fail(err,404,"V2 task not found");goto done;}
        vr_db_result_free(row);row=NULL;
        vr_json_value supplied=vr_json_object_get_last_value(input,vr_json_root_value(input),"meta");
        if(vr_json_value_is_object(input,supplied)&&!vr_json_value_write(input,supplied,RUN_REVIEW_BODY_MAX,&provided,&provided_n,err))goto done;
        /* Rust Option::or eagerly reads saved metadata even for explicit meta. */
        if(!run_read_meta(tx,root,task,&saved,&saved_n,err)){status=error_status(err);goto done;}
        if(!provided&&!saved){status=run_fail(err,400,"publish review requires Bilibili metadata");goto done;}
        if((provided&&!run_numeric_exact(body,length))||(saved&&!run_numeric_exact(saved,saved_n))){
            status=run_fail(err,501,"publication review numeric fingerprint is not qualified");goto done;}
        if(!vr_publish_meta_normalize_json(provided?provided:saved,provided?provided_n:saved_n,&meta,err)){
            status=error_status(err);goto done;}
    }
    /* Direct ensure_approved uses the exact already typed ArchiveMeta
     * snapshot, rather than task action publish_meta normalization/saved
     * fallback. Rust prepare does not take task visibility ownership here;
     * B89 admission checks the task under the original transaction. */
    if(!vr_json_parse(meta,strlen(meta),65536U,&meta_doc,err)||
       !vr_settings_review_json_tx(tx,&cfg,&cfg_n,err)||
       !vr_json_parse(cfg,cfg_n,4U*1024U*1024U,&settings,err)){
        status=error_status(err);goto done;}
    (void)vr_json_object_bool(settings,"enabled",&enabled);
    if(!run_trim(meta_doc,"title",&text[0],&n[0])||!run_trim(meta_doc,"desc",&text[1],&n[1])||
       !load_subtitle_tx(db,tx,root,task,&sub,&sub_n,err)){status=err->code==VR_ERROR_UNAVAILABLE?501:error_status(err);goto done;}
    if(sub_n>RUN_REVIEW_BODY_MAX){status=run_fail(err,501,"deterministic review subtitle exceeds migration budget");goto done;}
    if(memchr(text[0],0,n[0])||memchr(text[1],0,n[1])){status=run_fail(err,501,"review metadata contains an unsupported zero byte");goto done;}
    text[2]=sub;n[2]=sub_n;
    if(!run_chars(sub,sub_n,&chars)||!(title=run_limited(text[0],n[0],120))||!(summary=run_limited(text[1],n[1],3000))||
       !review_fingerprint(meta,strlen(meta),cfg,cfg_n,sub,sub_n,fp,err))goto done;
    if(enabled&&!force){
        status=cached_review(tx,task,fp,response,err);
        if(status!=200)goto done;
        if(*response){
            if(cancel&&atomic_load(cancel)){status=run_fail(err,503,"review canceled");goto done;}
            goto done; /* matched decision, no new check time or DB write */
        }
        status=500;
    }
    if(enabled){
        UErrorCode ue=U_ZERO_ERROR;map=ucasemap_open("",0,&ue);
        if(U_FAILURE(ue)||!map)goto done;
        for(size_t i=0;i<3;i++){lower[i]=run_lower(map,text[i],n[i],&ln[i]);if(!lower[i])goto done;}
        vr_json_value words=vr_json_object_get_value(settings,vr_json_root_value(settings),"blocked_words");
        size_t count=vr_json_value_size(settings,words);
        if(count>300)goto done;
        for(size_t i=0;i<count;i++){
            if(cancel&&atomic_load(cancel))goto done;
            const char *word=NULL;size_t wn=0,wl=0;
            if(!vr_json_value_is_string(settings,vr_json_array_get_value(settings,words,i),&word,&wn))goto done;
            char *w=run_lower(map,word,wn,&wl);if(!w)goto done;
            bool hit=false;
            for(size_t k=0;k<3;k++)if(wl&&memmem(lower[k],ln[k],w,wl)){hit=true;break;}
            free(w);if(hit){matches[matched]=word;match_n[matched++]=wn;}
        }
        if(matched){
            mode="blocked_words";risk="blocked_word";
            size_t rn=strlen("命中违禁词：");for(size_t i=0;i<matched;i++)rn+=match_n[i]+(i?2U:0U);
            reason=malloc(rn+1U);if(!reason)goto done;
            size_t pos=strlen("命中违禁词：");memcpy(reason,"命中违禁词：",pos);
            for(size_t i=0;i<matched;i++){if(i){memcpy(reason+pos,", ",2);pos+=2;}memcpy(reason+pos,matches[i],match_n[i]);pos+=match_n[i];}
            reason[pos]=0;
        }else{
            missing=!*title&&!*summary&&sub_n==0;
            bool local_failure=false;
            if(!missing&&!transport&&!trusted&&!configured){
                status=review_local_provider_failure(tx,&local_failure,err);
                if(status!=200)goto done;
                status=500;
                if(!local_failure){status=run_fail(err,501,"AI publication review is not migrated");goto done;}
            }
            if(missing){
                mode="input_missing";risk="input_missing";reason=strdup("缺少可供审核的标题、简介或字幕");
                if(!reason)goto done;
            }else if(local_failure){
                mode="config_missing";risk="review_unavailable";
                reason=strdup("AI 审核无法完成，请检查模型配置与服务并重试");
                if(!reason)goto done;
            }else{
                const char *rules="";size_t rules_n=0;
                (void)vr_json_value_is_string(settings,vr_json_object_get_value(settings,vr_json_root_value(settings),"ai_rules"),&rules,&rules_n);
                if(!rules)rules="";
                /* Snapshot and fingerprint are captured; Rust performs its
                 * model calls without an open task/settings transaction. No
                 * advisory or task row lock may span provider IO/usage writes. */
                bool released=vr_db_transaction_rollback_checked(tx);tx=NULL;
                if(!released)goto done;
                int model_status=trusted?vr_review_model_run_trusted(db,task,
                   (vr_review_text){title,strlen(title)},(vr_review_text){summary,strlen(summary)},
                   (vr_review_text){sub,sub_n},(vr_review_text){rules,rules_n},authority,cancel,&model_report,err):
                   social_fixture?vr_review_model_run_fixture(db,task,
                   (vr_review_text){title,strlen(title)},(vr_review_text){summary,strlen(summary)},
                   (vr_review_text){sub,sub_n},(vr_review_text){rules,rules_n},social_fixture,cancel,&model_report,err):
                   vr_review_model_run_v1(db,task,
                   (vr_review_text){title,strlen(title)},(vr_review_text){summary,strlen(summary)},
                   (vr_review_text){sub,sub_n},(vr_review_text){rules,rules_n},cancel,&model_report,err);
                if(model_status==502){
                    vr_error_clear(err);mode="config_missing";risk="review_unavailable";
                    reason=strdup("AI 审核无法完成，请检查模型配置与服务并重试");
                    if(!reason)goto done;
                }else if(model_status==200){
                    mode="ai";
                    if(!model_report||!vr_json_parse(model_report,strlen(model_report),65536U,&model_doc,err)||
                       !vr_json_object_bool(model_doc,"approved",&approved))goto done;
                }else{status=model_status;goto done;}
            }
        }
        if(!run_time(now))goto done;
    }
    if(!vr_json_parse("{}",2,16,&result,err)||
       !vr_json_object_set_bool(result,"enabled",enabled,err)||!vr_json_object_set_bool(result,"checked",enabled,err)||
       !(enabled?vr_json_object_set_bool(result,"ok",approved,err):vr_json_object_set_null(result,"ok",err))||
       !vr_json_object_set_string_array(result,"matched_blocked_words",matches,match_n,matched,err)||
       !(enabled?vr_json_object_set_string(result,"review_mode",mode,strlen(mode),err):vr_json_object_set_null(result,"review_mode",err))||
       !(missing?vr_json_object_set_null(result,"title",err):vr_json_object_set_string(result,"title",title,strlen(title),err))||
       !(missing?vr_json_object_set_null(result,"summary",err):vr_json_object_set_string(result,"summary",summary,strlen(summary),err))||
       !vr_json_object_set_i64(result,"subtitle_chars",(int64_t)chars,err)||
       !(enabled?vr_json_object_set_string(result,"checked_at",now,strlen(now),err):vr_json_object_set_null(result,"checked_at",err)))goto done;
    if(model_doc){
        vr_json_value m=vr_json_root_value(model_doc);
        static const char *fields[]={"reason","risk_tags","batches_total","batches_checked"};
        for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++){
            vr_json_value value=vr_json_object_get_value(model_doc,m,fields[i]);
            if(!value||!vr_json_object_copy_value_last(result,fields[i],model_doc,value,err))goto done;
        }
    }else if(!(enabled?vr_json_object_set_string(result,"reason",reason,strlen(reason),err):vr_json_object_set_null(result,"reason",err))||
       !vr_json_object_set_string_array(result,"risk_tags",risk?&risk:NULL,risk?(size_t[]){strlen(risk)}:NULL,risk?1:0,err))goto done;
    if(!vr_json_write(result,response,&length,err))goto done;
    if(cancel&&atomic_load(cancel))goto done;
    if(enabled){
        const char *p[]={task,fp,approved?"true":"false",*response};
        static const char sql[]="UPDATE tasks SET publish_review_fingerprint=$2,publish_review_approved=$3::boolean,publish_review_result=$4::jsonb,publish_review_checked_at=now() WHERE id=$1::uuid AND runtime_owner='rust'";
        if(tx){
            if(!run_exec(tx,sql,4,p,err))goto done;
            if(cancel&&atomic_load(cancel))goto done;
            if(!vr_db_transaction_commit(tx,err)){tx=NULL;goto done;}tx=NULL;
        }else{
            /* One independent original UPDATE after actual review. Concurrent
             * settings/meta changes cannot turn this snapshot into current
             * approval: GET and ensure_approved compare its fingerprint. */
            vr_db_result *written=NULL;
            bool ok=vr_db_query_params(db,sql,4,p,&written,err);
            vr_db_result_free(written);if(!ok)goto done;
        }
    }
    status=200;
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    vr_json_document_free(input);vr_json_document_free(meta_doc);vr_json_document_free(settings);vr_json_document_free(result);vr_json_document_free(model_doc);
    free(saved);free(provided);free(meta);free(cfg);free(sub);free(title);free(summary);free(reason);free(model_report);
    for(size_t i=0;i<3;i++)free(lower[i]);
    if(map)ucasemap_close(map);
    return status;
}

int vr_publish_review_run_with_transport(vr_db_pool *db,const char *root,const char *task,const char *body,size_t length,
    const atomic_bool *cancel,vr_review_transport transport,void *transport_context,
    char **response,bool *plain_error,vr_error *err){
    return review_impl(db,root,task,body,length,NULL,true,NULL,cancel,transport,transport_context,REVIEW_TRUST_NONE,NULL,response,plain_error,err);
}
static int ensure_decision(int status,char *response,bool social,vr_error *err){
    vr_json_document *doc=NULL;
    if(status==200){
        if(!response||!vr_json_parse(response,strlen(response),4U*1024U*1024U,&doc,err)||!vr_json_root_is_object(doc)){
            status=run_fail(err,501,"publication review decision is not qualified");
        }else{
            bool enabled=false,ok=false;
            if(!vr_json_object_bool(doc,"enabled",&enabled))status=run_fail(err,501,"publication review decision is not qualified");
            else if(enabled&&(!vr_json_object_bool(doc,"ok",&ok)||!ok))
                status=run_fail(err,409,social?"conflict: publication is blocked by the current review decision":
                                               "Bilibili publication is blocked by the current review decision");
        }
    }
    free(response);vr_json_document_free(doc);return status;
}

static int ensure_approved_direct(vr_db_pool *db,const char *root,const char *task,const char *snapshot,
    const atomic_bool *cancel,vr_review_transport transport,void *transport_context,review_trust_mode mode,vr_error *err){
    if(!db||!root||!task||!snapshot)return run_fail(err,500,"internal server error");
    char *response=NULL;bool plain=false;
    int status=review_impl(db,root,task,NULL,0,snapshot,false,NULL,cancel,transport,transport_context,mode,NULL,&response,&plain,err);
    return ensure_decision(status,response,false,err);
}
int vr_publish_review_ensure_approved_v1(vr_db_pool *db,const char *root,const char *task,const char *snapshot,
    const atomic_bool *cancel,vr_error *err){
    return ensure_approved_direct(db,root,task,snapshot,cancel,NULL,NULL,REVIEW_V1,err);
}
int vr_publish_review_ensure_approved(vr_db_pool *db,const char *root,const char *task,const char *snapshot,
    const atomic_bool *cancel,vr_review_transport transport,void *transport_context,vr_error *err){
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE) || VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE != 1
    return run_fail(err,501,"Bilibili admission review bridge is not enabled");
#endif
    return ensure_approved_direct(db,root,task,snapshot,cancel,transport,transport_context,REVIEW_TRUST_NONE,err);
}
int vr_publish_review_ensure_social_v1(vr_db_pool *db,const char *root,const char *task,
    const char *meta,const atomic_bool *cancel,vr_error *err){
    if(!db||!root||!review_trusted_task(task)||!meta)
        return run_fail(err,500,"internal server error");
    char *response=NULL;bool plain=false;
    int status=review_impl(db,root,task,NULL,0,meta,false,NULL,cancel,NULL,NULL,
                           REVIEW_V1_SOCIAL,NULL,&response,&plain,err);
    return ensure_decision(status,response,true,err);
}

int vr_publish_review_ensure_social_approved(vr_db_pool *db,const char *root,const char *task,const char *meta,
    const vr_review_fixture_context *fixture,const atomic_bool *cancel,vr_error *err){
#if !defined(VR_ENABLE_QUALIFIED_SOCIAL_REVIEW_DRAFT) || VR_ENABLE_QUALIFIED_SOCIAL_REVIEW_DRAFT != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT) || VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT != 1
    (void)db;(void)root;(void)task;(void)meta;(void)fixture;(void)cancel;
    return run_fail(err,501,"generic social publication review is not enabled");
#endif
    if(!db||!root||!task||!meta||!fixture||fixture->database!=db||!fixture->storage_root||
       strcmp(root,fixture->storage_root)||!vr_review_fixture_validate(fixture,cancel,err))
        return run_fail(err,501,"generic social publication review fixture not qualified");
    char *response=NULL;bool plain=false;
    int status=review_impl(db,root,task,NULL,0,meta,false,fixture,cancel,vr_review_fixture_transport,(void*)fixture,REVIEW_TRUST_NONE,NULL,&response,&plain,err);
    return ensure_decision(status,response,false,err);
}

int vr_publish_review_run_trusted(vr_db_pool *db,const char *root,const char *task,const char *body,size_t length,
    const vr_review_trusted_authority *authority,const atomic_bool *cancel,char **response,bool *plain_error,vr_error *err){
    if(!response||*response||!plain_error)return run_fail(err,500,"internal server error");
    *response=NULL;*plain_error=false;
    if(!vr_review_trusted_binding_allowed(authority))return run_fail(err,501,"publication review trusted authority not qualified");
    return review_impl(db,root,task,body,length,NULL,true,NULL,cancel,NULL,NULL,REVIEW_TRUST_FORCE,authority,response,plain_error,err);
}
int vr_publish_review_ensure_approved_trusted(vr_db_pool *db,const char *root,const char *task,
    const char *snapshot,const vr_review_trusted_authority *authority,const atomic_bool *cancel,vr_error *err){
#if !defined(VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE) || VR_ENABLE_QUALIFIED_BILIBILI_ADMISSION_BRIDGE != 1
    return run_fail(err,501,"Bilibili admission review bridge is not enabled");
#endif
    if(!vr_review_trusted_binding_allowed(authority)||!snapshot)return run_fail(err,501,"publication review trusted authority not qualified");
    char *response=NULL;bool plain=false;
    int status=review_impl(db,root,task,NULL,0,snapshot,false,NULL,cancel,NULL,NULL,REVIEW_TRUST_DIRECT,authority,&response,&plain,err);
    return ensure_decision(status,response,false,err);
}
int vr_publish_review_ensure_social_approved_trusted(vr_db_pool *db,const char *root,const char *task,
    const char *meta,const vr_review_trusted_authority *authority,const atomic_bool *cancel,vr_error *err){
#if !defined(VR_WITH_SOCIAL_REVIEW_TRUSTED_BINDING) || VR_WITH_SOCIAL_REVIEW_TRUSTED_BINDING != 1
    return run_fail(err,501,"social publication review trusted binding not enabled");
#endif
    if(!vr_review_trusted_binding_allowed(authority)||!meta)return run_fail(err,501,"publication review trusted authority not qualified");
    char *response=NULL;bool plain=false;
    int status=review_impl(db,root,task,NULL,0,meta,false,NULL,cancel,NULL,NULL,REVIEW_TRUST_SOCIAL,authority,&response,&plain,err);
    return ensure_decision(status,response,false,err);
}

int vr_publish_review_run(vr_db_pool *db,const char *root,const char *task,const char *body,size_t length,
    const atomic_bool *cancel,char **response,bool *plain_error,vr_error *err){
    return review_impl(db,root,task,body,length,NULL,true,NULL,cancel,NULL,NULL,REVIEW_V1,NULL,response,plain_error,err);
}
