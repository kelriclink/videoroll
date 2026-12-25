#include "subtitle_request.h"

#include "videoroll/publish_meta.h"
#include "videoroll/storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unicode/uchar.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

typedef enum { STRING, BOOLEAN, INTEGER } field_type;

typedef struct {
    const char *input;
    const char *output;
    field_type type;
    int64_t min;
    int64_t max;
} option_field;

static bool invalid(vr_error *error, const char *message) {
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s", message);
    return false;
}

bool vr_subtitle_uuid(const char *input, size_t length, char output[37]) {
    if (input == NULL) return false;
    if (length == 45U && memcmp(input, "urn:uuid:", 9U) == 0) {
        input += 9U;
        length = 36U;
    } else if (length == 38U && input[0] == '{' && input[37] == '}') {
        ++input;
        length = 36U;
    }
    if (length != 32U && length != 36U) return false;
    size_t i = 0U;
    for (size_t j = 0U; j < 36U; ++j) {
        if (j == 8U || j == 13U || j == 18U || j == 23U) {
            if (length == 36U && input[i++] != '-') return false;
            output[j] = '-';
        } else {
            char c = input[i++];
            if (c >= 'A' && c <= 'F') c = (char)(c + ('a' - 'A'));
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
            output[j] = c;
        }
    }
    output[36] = '\0';
    return true;
}

static void trim(const char *text, size_t length, size_t *start, size_t *end) {
    *start = length;
    *end = length;
    int32_t i = 0;
    while (i < (int32_t)length) {
        int32_t offset = i;
        UChar32 c;
        U8_NEXT((const uint8_t *)text, i, (int32_t)length, c);
        if (u_isUWhiteSpace(c)) continue;
        if (*start == length) *start = (size_t)offset;
        *end = (size_t)i;
    }
}

bool vr_subtitle_nonblank(const char *text, size_t length) {
    size_t start, end;
    trim(text, length, &start, &end);
    return end > start;
}

static bool one_of(const char *s, const char *const values[], size_t count) {
    for (size_t i = 0U; i < count; ++i) if (strcmp(s, values[i]) == 0) return true;
    return false;
}

static bool owned_key(const char *key, size_t length, const char *task) {
    static const char *const native_dirs[] = {
        "raw", "sub", "render", "dubbing", "artifacts", "youtube-meta", "subtitles"
    };
    static const char *const original_dirs[] = {"raw", "final", "sub", "work", "log", "meta", "dub"};
    char directory[32];
    char owner[37];
    if (length > 512U || !vr_storage_key_valid(key, length)) return false;
    bool native = strncmp(key, "v2/", 3U) == 0;
    const char *category = native ? key + 3U : key;
    const char *part = strchr(category, '/');
    if (part == NULL || (size_t)(part - category) >= sizeof(directory)) return native;
    size_t count = (size_t)(part - category);
    memcpy(directory, category, count);
    directory[count] = '\0';
    if (!one_of(directory, native ? native_dirs : original_dirs,
                native ? COUNT(native_dirs) : COUNT(original_dirs))) return native;
    ++part;
    const char *end = strchr(part, '/');
    size_t owner_length = end != NULL ? (size_t)(end - part) : strlen(part);
    if (!vr_subtitle_uuid(part, owner_length, owner)) return native;
    return strcmp(owner, task) == 0 && (native || end != NULL);
}

static vr_json_value optional(const vr_json_document *doc, vr_json_value object,
                              const char *key) {
    vr_json_value value = vr_json_object_get_value(doc, object, key);
    return vr_json_value_is_null(doc, value) ? NULL : value;
}

static const char *string(const vr_json_document *doc, vr_json_value value) {
    const char *text;
    size_t length;
    return vr_json_value_is_string(doc, value, &text, &length) &&
           memchr(text, '\0', length) == NULL ? text : NULL;
}

static bool keys_allowed(const vr_json_document *doc, vr_json_value object,
                         const char *const keys[], size_t count, const char *name,
                         vr_error *error) {
    if (!vr_json_value_is_object(doc, object)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be an object", name);
        return false;
    }
    for (size_t i = 0U; i < vr_json_value_size(doc, object); ++i) {
        const char *key;
        size_t length;
        vr_json_value value;
        if (!vr_json_object_entry_at(doc, object, i, &key, &length, &value)) return false;
        if (memchr(key, '\0', length) == NULL && one_of(key, keys, count)) continue;
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "%s.%.80s is unsupported by native Rust subtitle jobs", name, key);
        return false;
    }
    return true;
}

static bool platform_is(const char *value, size_t length, const char *expected) {
    return value != NULL && strlen(expected) == length &&
           memcmp(value, expected, length) == 0;
}

static bool requested_platform(const char *value, size_t length,
                               const char *const platforms[], size_t count) {
    for (size_t index = 0U; index < count; ++index) {
        if (strlen(platforms[index]) == length &&
            memcmp(value, platforms[index], length) == 0) return true;
    }
    return false;
}

static bool lowercase_utf8(const char *text, size_t length, char **output,
                           vr_error *error) {
    UErrorCode status = U_ZERO_ERROR;
    UChar *source = NULL;
    UChar *lower = NULL;
    int32_t source_length = 0;
    int32_t lower_length = 0;
    int32_t utf8_length = 0;
    bool okay = false;
    *output = NULL;
    if (length > (size_t)INT32_MAX) return invalid(error, "invalid after_render metadata text");
    (void)u_strFromUTF8(NULL, 0, &source_length, text, (int32_t)length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status))
        return invalid(error, "invalid after_render metadata text");
    status = U_ZERO_ERROR;
    source = calloc((size_t)source_length + 1U, sizeof(*source));
    if (source == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize after_render tags");
        return false;
    }
    (void)u_strFromUTF8(source, source_length + 1, NULL, text, (int32_t)length, &status);
    if (U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    lower_length = u_strToLower(NULL, 0, source, source_length, "root", &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    lower = calloc((size_t)lower_length + 1U, sizeof(*lower));
    if (lower == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize after_render tags");
        goto done;
    }
    lower_length = u_strToLower(lower, lower_length + 1, source, source_length, "root", &status);
    if (U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    (void)u_strToUTF8(NULL, 0, &utf8_length, lower, lower_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) goto done;
    status = U_ZERO_ERROR;
    *output = malloc((size_t)utf8_length + 1U);
    if (*output == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to normalize after_render tags");
        goto done;
    }
    (void)u_strToUTF8(*output, utf8_length + 1, NULL, lower, lower_length, &status);
    if (U_FAILURE(status)) {
        free(*output);
        *output = NULL;
        goto done;
    }
    okay = true;
done:
    if (!okay && error->code == VR_ERROR_NONE)
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid after_render metadata text");
    free(source);
    free(lower);
    return okay;
}

static bool add_sau_tag(const char *text, size_t length, char *keys[],
                        size_t *count, vr_error *error) {
    size_t start, end;
    char *key = NULL;
    trim(text, length, &start, &end);
    if (end <= start) return true;
    while (start < end && text[start] == '#') ++start;
    if (start == end) return true;
    if (!lowercase_utf8(text + start, end - start, &key, error)) return false;
    for (size_t index = 0U; index < *count; ++index) {
        if (strcmp(keys[index], key) == 0) {
            free(key);
            return true;
        }
    }
    if (*count >= 10U) {
        free(key);
        return invalid(error, "xiaohongshu accepts at most 10 tags");
    }
    keys[(*count)++] = key;
    return true;
}

static bool sau_tag_text(const vr_json_document *doc, vr_json_value value,
                         const char **text, size_t *length, char **owned,
                         vr_error *error) {
    *owned = NULL;
    if (vr_json_value_is_string(doc, value, text, length)) return true;
    double number;
    if (!vr_json_value_number(doc, value, &number)) {
        *text = "";
        *length = 0U;
        return true;
    }
    if (!vr_json_value_write(doc, value, 256U, owned, length, error)) return false;
    *text = *owned;
    return true;
}

static bool validate_xiaohongshu_tags(const vr_json_document *doc, vr_json_value meta,
                                      vr_error *error) {
    char *keys[10] = {0};
    size_t unique = 0U;
    bool okay = false;
    vr_json_value tags = vr_json_object_get_value(doc, meta, "tags");
    if (tags == NULL || vr_json_value_is_null(doc, tags)) return true;
    if (vr_json_value_is_array(doc, tags)) {
        size_t count = vr_json_value_size(doc, tags);
        for (size_t index = 0U; index < count; ++index) {
            const char *text;
            size_t length;
            char *owned = NULL;
            if (!sau_tag_text(doc, vr_json_array_get_value(doc, tags, index),
                              &text, &length, &owned, error) ||
                !add_sau_tag(text, length, keys, &unique, error)) {
                free(owned);
                goto done;
            }
            free(owned);
        }
        okay = true;
        goto done;
    }
    {
        const char *text = NULL;
        size_t length = 0U;
        char *owned = NULL;
        if (!sau_tag_text(doc, tags, &text, &length, &owned, error)) goto done;
        size_t start = 0U;
        size_t index = 0U;
        while (index < length) {
            size_t delimiter = 0U;
            if (text[index] == ',') delimiter = 1U;
            else if (index + 2U < length && (unsigned char)text[index] == 0xefU &&
                     (unsigned char)text[index + 1U] == 0xbcU &&
                     (unsigned char)text[index + 2U] == 0x8cU) delimiter = 3U;
            if (delimiter != 0U) {
                if (!add_sau_tag(text + start, index - start, keys, &unique, error)) {
                    free(owned);
                    goto done;
                }
                index += delimiter;
                start = index;
            } else {
                int32_t next = (int32_t)index;
                UChar32 codepoint;
                U8_NEXT((const uint8_t *)text, next, (int32_t)length, codepoint);
                if (codepoint < 0) {
                    free(owned);
                    invalid(error, "invalid after_render metadata tags");
                    goto done;
                }
                index = (size_t)next;
            }
        }
        if (!add_sau_tag(text + start, length - start, keys, &unique, error)) {
            free(owned);
            goto done;
        }
        free(owned);
    }
    okay = true;
done:
    for (size_t index = 0U; index < unique; ++index) free(keys[index]);
    return okay;
}

static bool validate_sau_meta(const vr_json_document *doc, vr_json_value meta,
                              const char *platform, vr_error *error) {
    char *serialized = NULL;
    size_t serialized_length = 0U;
    vr_json_value title;
    const char *text = NULL;
    size_t length = 0U;
    double number;
    bool okay = false;
    if (!vr_json_value_is_object(doc, meta) ||
        !vr_json_value_write(doc, meta, 64U * 1024U, &serialized,
                             &serialized_length, error)) {
        if (error->code == VR_ERROR_NONE)
            invalid(error, "meta must be a JSON object <=64 KiB");
        free(serialized);
        return false;
    }
    (void)serialized_length;
    title = vr_json_object_get_value(doc, meta, "title");
    if (vr_json_value_is_string(doc, title, &text, &length)) {
        if (!vr_subtitle_nonblank(text, length)) {
            invalid(error, "meta.title is required");
            goto done;
        }
    } else if (!vr_json_value_number(doc, title, &number)) {
        invalid(error, "meta.title is required");
        goto done;
    }
    if (strcmp(platform, "xiaohongshu") == 0 &&
        !validate_xiaohongshu_tags(doc, meta, error)) goto done;
    okay = true;
done:
    free(serialized);
    return okay;
}

/* Standalone config receives serde_json::Value (last decoded key wins)
 * and then deserializes the entire PublishAllRequest before validation.
 * The other request modes retain their existing parser. */
static bool publish_string_shape(const vr_json_document *doc,vr_json_value v) {
    const char *text;size_t len;
    return vr_json_value_is_string(doc,v,&text,&len);
}
static bool standalone_publish_payload(const vr_json_document *doc,vr_json_value payload,
                                       char **serialized,vr_error *error) {
    enum {ACCOUNT,PLATFORMS,ACCOUNTS,VIDEO,PARTS,COVER,MODE,META,METAS,OPTIONS,SKIP,FORCE,FRESH,FIELDS};
    static const char *const names[FIELDS]={"account_id","platforms","account_ids","video_key","video_parts",
        "cover_key","typeid_mode","meta","platform_meta","platform_options","skip_review","force_retry","fresh_batch"};
    vr_json_value vals[FIELDS]={0};
    static const size_t strings[]={ACCOUNT,VIDEO,COVER,MODE},maps[]={ACCOUNTS,METAS,OPTIONS};
    const char *platforms[4]={0};
    size_t n;
    const char *typed_error="invalid after_render PublishAllRequest";
    *serialized=NULL;
    if(!vr_json_value_is_object(doc,payload))return invalid(error,typed_error);
    for(size_t i=0;i<vr_json_value_size(doc,payload);++i){
        const char *k;size_t len;vr_json_value v;
        if(!vr_json_object_entry_at(doc,payload,i,&k,&len,&v))return false;
        size_t j=0;
        for(;j<FIELDS;++j)if(platform_is(k,len,names[j]))break;
        if(j==FIELDS||vals[j])return invalid(error,typed_error);
        vals[j]=v;
    }
    for(size_t j=0;j<COUNT(strings);++j){
        vr_json_value v=vals[strings[j]];
        if(v&&!vr_json_value_is_null(doc,v)&&!publish_string_shape(doc,v))
            return invalid(error,typed_error);
    }
    for(size_t j=0;j<COUNT(maps);++j){
        vr_json_value v=vals[maps[j]];
        if(v&&!vr_json_value_is_object(doc,v))return invalid(error,typed_error);
    }
    if(vals[PARTS]&&!vr_json_value_is_null(doc,vals[PARTS])&&!vr_json_value_is_array(doc,vals[PARTS]))
        return invalid(error,typed_error);
    if(vals[PLATFORMS]&&!vr_json_value_is_null(doc,vals[PLATFORMS])){
        if(!vr_json_value_is_array(doc,vals[PLATFORMS]))return invalid(error,typed_error);
        for(size_t i=0;i<vr_json_value_size(doc,vals[PLATFORMS]);++i)
            if(!publish_string_shape(doc,vr_json_array_get_value(doc,vals[PLATFORMS],i)))
                return invalid(error,typed_error);
    }
    for(size_t i=0;vals[ACCOUNTS]&&i<vr_json_value_size(doc,vals[ACCOUNTS]);++i){
        const char *k;size_t len;vr_json_value v;
        if(!vr_json_object_entry_at(doc,vals[ACCOUNTS],i,&k,&len,&v)||
           !publish_string_shape(doc,v))return invalid(error,typed_error);
    }
    bool bypass=false;
    for(size_t j=SKIP;j<=FRESH;++j){
        bool flag=false;
        if(vals[j]&&!vr_json_value_is_bool(doc,vals[j],&flag))return invalid(error,typed_error);
        bypass|=flag;
    }
    if(!vals[PLATFORMS]||vr_json_value_is_null(doc,vals[PLATFORMS]))
        return invalid(error,"explicit after_render platforms required");
    n=vr_json_value_size(doc,vals[PLATFORMS]);
    if(!n||n>4U||bypass||(vals[PARTS]&&vr_json_value_is_array(doc,vals[PARTS])&&vr_json_value_size(doc,vals[PARTS])))
        return invalid(error,"after_render requires explicit targets without bypass, forced retry, fresh batch or preselected P2");
    for(size_t i=0;i<n;++i){
        const char *p=string(doc,vr_json_array_get_value(doc,vals[PLATFORMS],i));
        if(!p||(strcmp(p,"bilibili")&&strcmp(p,"douyin")&&strcmp(p,"xiaohongshu")&&strcmp(p,"kuaishou")))
            return invalid(error,"unsupported SAU publish platform");
        for(size_t j=0;j<i;++j)if(!strcmp(p,platforms[j]))
            return invalid(error,"duplicate after_render platform");
        platforms[i]=p;
        vr_json_value account=vals[ACCOUNTS]?vr_json_object_get_value(doc,vals[ACCOUNTS],p):NULL;
        if(!account)account=vals[ACCOUNT];
        if(account&&!vr_json_value_is_null(doc,account)){
            const char *text;size_t len;char normalized[37];
            if(!vr_json_value_is_string(doc,account,&text,&len)||!vr_subtitle_uuid(text,len,normalized))
                return invalid(error,"invalid after_render account UUID");
        }else if(strcmp(p,"bilibili"))return invalid(error,"explicit SAU account required for after_render");
        vr_json_value meta=vals[METAS]?vr_json_object_get_value(doc,vals[METAS],p):NULL;
        if(!meta&&vals[META]&&!vr_json_value_is_null(doc,vals[META]))meta=vals[META];
        if(meta){
            if(!strcmp(p,"bilibili")){
                char *raw=NULL,*normalized=NULL;size_t length=0;
                bool ok=vr_json_value_write(doc,meta,2U*1024U*1024U,&raw,&length,error)&&
                    vr_publish_meta_normalize_json(raw,length,&normalized,error);
                free(raw);free(normalized);if(!ok)return false;
            }else if(!validate_sau_meta(doc,meta,p,error))return false;
        }else if(strcmp(p,"bilibili"))return invalid(error,"explicit SAU metadata required for after_render");
    }
    for(size_t j=0;j<COUNT(maps);++j){
        vr_json_value map=vals[maps[j]];
        for(size_t i=0;map&&i<vr_json_value_size(doc,map);++i){
            const char *key;size_t len;vr_json_value v;
            if(!vr_json_object_entry_at(doc,map,i,&key,&len,&v)||!requested_platform(key,len,platforms,n))
                return invalid(error,"after_render settings for unrequested platform");
        }
    }
    if(vals[MODE]&&!vr_json_value_is_null(doc,vals[MODE])){
        const char *mode=string(doc,vals[MODE]);
        if(!requested_platform("bilibili",8U,platforms,n))return invalid(error,"typeid_mode requires Bilibili");
        if(!mode||(strcmp(mode,"meta")&&strcmp(mode,"bilibili_predict")&&strcmp(mode,"ai_summary")))
            return invalid(error,"unsupported after_render typeid_mode");
    }
    for(size_t i=0;vals[OPTIONS]&&i<vr_json_value_size(doc,vals[OPTIONS]);++i){
        const char *key;size_t len;vr_json_value v;
        char *raw=NULL;size_t length=0;
        if(!vr_json_object_entry_at(doc,vals[OPTIONS],i,&key,&len,&v))return false;
        bool ok=vr_json_value_is_object(doc,v)&&vr_json_value_write(doc,v,16384U,&raw,&length,error);
        free(raw);if(!ok)return invalid(error,"invalid after_render platform options");
    }
    const size_t keys[]={VIDEO,COVER};
    for(size_t j=0;j<COUNT(keys);++j)if(vals[keys[j]]&&!vr_json_value_is_null(doc,vals[keys[j]])){
        const char *key;size_t len;
        if(!vr_json_value_is_string(doc,vals[keys[j]],&key,&len))return invalid(error,typed_error);
        if(!len)vals[keys[j]]=NULL;
        else if(!vr_storage_key_valid(key,len))return invalid(error,"invalid storage key");
    }
    /* Rust validates nested metadata copies, not their stored Value. Only
     * video_parts and empty optional storage keys are rewritten. */
    vals[PARTS]=NULL;
    vr_json_document *out=NULL,*empty=NULL;char *raw=NULL;size_t length=0;bool ok=false;
    if(!vr_json_parse("{}",2U,2U,&out,error)||!vr_json_parse("{}",2U,2U,&empty,error))goto done;
    for(size_t j=0;j<FIELDS;++j){
        if(vals[j]){
            if(!vr_json_object_copy_value_last(out,names[j],doc,vals[j],error))goto done;
        }else if(j==ACCOUNTS||j==METAS||j==OPTIONS){
            if(!vr_json_object_copy_value(out,names[j],empty,vr_json_root_value(empty),error))goto done;
        }else if(j>=SKIP){
            if(!vr_json_object_set_bool(out,names[j],false,error))goto done;
        }else if(!vr_json_object_set_null(out,names[j],error))goto done;
    }
    /* The setters above make out mutable. vr_json_write supports that
     * document; the canonical immutable-only writer does not. SQL binds
     * this bounded string as JSONB, so object ordering is immaterial. */
    if(!vr_json_write(out,&raw,&length,error))goto done;
    if(!raw||!length||length>2U*1024U*1024U){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"after_render payload encode failed");
        goto done;
    }
    *serialized=raw;raw=NULL;ok=true;
done:
    free(raw);vr_json_document_free(empty);vr_json_document_free(out);
    return ok;
}

static bool validate_after_render_publish(const vr_json_document *doc,
                                          vr_json_value payload,
                                          char **serialized, vr_error *error) {
    static const char *const fields[] = {
        "account_id", "platforms", "account_ids", "video_key", "video_parts",
        "cover_key", "typeid_mode", "meta", "platform_meta", "platform_options",
        "skip_review", "force_retry", "fresh_batch"
    };
    const char *platforms[4];
    size_t platform_count;
    vr_json_value platform_list = vr_json_object_get_value(doc, payload, "platforms");
    vr_json_value account_id_node = vr_json_object_get_value(doc, payload, "account_id");
    vr_json_value account_ids = vr_json_object_get_value(doc, payload, "account_ids");
    vr_json_value meta_node = vr_json_object_get_value(doc, payload, "meta");
    vr_json_value platform_meta = vr_json_object_get_value(doc, payload, "platform_meta");
    vr_json_value platform_options = vr_json_object_get_value(doc, payload, "platform_options");
    vr_json_value mode_node = vr_json_object_get_value(doc, payload, "typeid_mode");
    vr_json_value parts = vr_json_object_get_value(doc, payload, "video_parts");
    bool skip, force, fresh;
    size_t serialized_length = 0U;
    *serialized = NULL;
    if (!keys_allowed(doc, payload, fields, COUNT(fields), "after_render", error)) return false;
    if (!vr_json_value_is_array(doc, platform_list))
        return invalid(error, "explicit after_render platforms required");
    platform_count = vr_json_value_size(doc, platform_list);
    if (platform_count == 0U || platform_count > 4U)
        return invalid(error, "after_render requires explicit targets without bypass, forced retry, fresh batch or preselected P2");
    for (size_t index = 0U; index < platform_count; ++index) {
        const char *value;
        size_t length;
        vr_json_value node = vr_json_array_get_value(doc, platform_list, index);
        if (!vr_json_value_is_string(doc, node, &value, &length) || memchr(value, '\0', length) != NULL)
            return invalid(error, "invalid after_render PublishAllRequest");
        if (!platform_is(value, length, "bilibili") &&
            !platform_is(value, length, "douyin") &&
            !platform_is(value, length, "xiaohongshu") &&
            !platform_is(value, length, "kuaishou"))
            return invalid(error, "unsupported SAU publish platform");
        for (size_t previous = 0U; previous < index; ++previous) {
            if (strlen(platforms[previous]) == length &&
                memcmp(platforms[previous], value, length) == 0)
                return invalid(error, "duplicate after_render platform");
        }
        platforms[index] = value;
    }
    for (size_t index = 0U; index < 3U; ++index) {
        vr_json_value flag = vr_json_object_get_value(doc, payload,
            index == 0U ? "skip_review" : index == 1U ? "force_retry" : "fresh_batch");
        bool value = false;
        if (flag != NULL && !vr_json_value_is_bool(doc, flag, &value))
            return invalid(error, "invalid after_render PublishAllRequest");
        if (index == 0U) skip = value;
        else if (index == 1U) force = value;
        else fresh = value;
    }
    if (skip || force || fresh ||
        (parts != NULL && !vr_json_value_is_null(doc, parts) &&
         (!vr_json_value_is_array(doc, parts) || vr_json_value_size(doc, parts) != 0U)))
        return invalid(error, "after_render requires explicit targets without bypass, forced retry, fresh batch or preselected P2");
    if (account_id_node != NULL && !vr_json_value_is_null(doc, account_id_node) &&
        !vr_json_value_is_string(doc, account_id_node, NULL, NULL))
        return invalid(error, "invalid after_render account UUID");
    if (account_ids != NULL && !vr_json_value_is_object(doc, account_ids))
        return invalid(error, "invalid after_render PublishAllRequest");
    if (platform_meta != NULL && !vr_json_value_is_object(doc, platform_meta))
        return invalid(error, "invalid after_render PublishAllRequest");
    if (platform_options != NULL && !vr_json_value_is_object(doc, platform_options))
        return invalid(error, "invalid after_render PublishAllRequest");
    if (mode_node != NULL && !vr_json_value_is_null(doc, mode_node) &&
        !vr_json_value_is_string(doc, mode_node, NULL, NULL))
        return invalid(error, "invalid after_render PublishAllRequest");
    for (size_t index = 0U; index < 2U; ++index) {
        vr_json_value key_node = vr_json_object_get_value(doc, payload,
            index == 0U ? "video_key" : "cover_key");
        if (key_node != NULL && !vr_json_value_is_null(doc, key_node)) {
            const char *key;
            size_t key_length;
            if (!vr_json_value_is_string(doc, key_node, &key, &key_length) ||
                (key_length > 0U && !vr_storage_key_valid(key, key_length)))
                return invalid(error, "invalid after_render PublishAllRequest");
        }
    }
    if (account_id_node != NULL && !vr_json_value_is_null(doc, account_id_node)) {
        const char *value;
        size_t length;
        char normalized[37];
        if (!vr_json_value_is_string(doc, account_id_node, &value, &length) ||
            !vr_subtitle_uuid(value, length, normalized))
            return invalid(error, "invalid after_render account UUID");
    }
    for (size_t index = 0U; account_ids != NULL && index < vr_json_value_size(doc, account_ids); ++index) {
        const char *key;
        size_t key_length;
        vr_json_value value;
        const char *account;
        size_t account_length;
        char normalized[37];
        if (!vr_json_object_entry_at(doc, account_ids, index, &key, &key_length, &value) ||
            memchr(key, '\0', key_length) != NULL ||
            !requested_platform(key, key_length, platforms, platform_count) ||
            !vr_json_value_is_string(doc, value, &account, &account_length) ||
            !vr_subtitle_uuid(account, account_length, normalized))
            return invalid(error, "invalid after_render account UUID");
    }
    for (size_t index = 0U; platform_meta != NULL && index < vr_json_value_size(doc, platform_meta); ++index) {
        const char *key;
        size_t key_length;
        vr_json_value value;
        if (!vr_json_object_entry_at(doc, platform_meta, index, &key, &key_length, &value) ||
            memchr(key, '\0', key_length) != NULL ||
            !requested_platform(key, key_length, platforms, platform_count))
            return invalid(error, "after_render settings for unrequested platform");
    }
    for (size_t index = 0U; platform_options != NULL && index < vr_json_value_size(doc, platform_options); ++index) {
        const char *key;
        size_t key_length;
        vr_json_value value;
        char *options_json = NULL;
        size_t options_length = 0U;
        if (!vr_json_object_entry_at(doc, platform_options, index, &key, &key_length, &value) ||
            memchr(key, '\0', key_length) != NULL ||
            !requested_platform(key, key_length, platforms, platform_count))
            return invalid(error, "after_render settings for unrequested platform");
        if (!vr_json_value_is_object(doc, value) ||
            !vr_json_value_write(doc, value, 16384U, &options_json, &options_length, error)) {
            free(options_json);
            if (error->code == VR_ERROR_NONE) invalid(error, "invalid after_render platform options");
            return false;
        }
        (void)options_length;
        free(options_json);
    }
    for (size_t index = 0U; index < platform_count; ++index) {
        const char *platform = platforms[index];
        vr_json_value target_account = account_ids == NULL ? NULL :
            vr_json_object_get_value(doc, account_ids, platform);
        vr_json_value target_meta = platform_meta == NULL ? NULL :
            vr_json_object_get_value(doc, platform_meta, platform);
        vr_json_value selected_meta = target_meta != NULL ? target_meta : meta_node;
        bool has_selected_meta = target_meta != NULL ||
            (meta_node != NULL && !vr_json_value_is_null(doc, meta_node));
        if (target_account == NULL) target_account = account_id_node;
        if (target_account != NULL && !vr_json_value_is_null(doc, target_account)) {
            const char *account;
            size_t account_length;
            char normalized[37];
            if (!vr_json_value_is_string(doc, target_account, &account, &account_length) ||
                !vr_subtitle_uuid(account, account_length, normalized))
                return invalid(error, "invalid after_render account UUID");
        } else if (strcmp(platform, "bilibili") != 0) {
            return invalid(error, "explicit SAU account required for after_render");
        }
        if (has_selected_meta) {
            if (strcmp(platform, "bilibili") == 0) {
                char *raw_meta = NULL;
                char *normalized_meta = NULL;
                size_t raw_meta_length = 0U;
                bool valid;
                valid = vr_json_value_write(doc, selected_meta, 2U * 1024U * 1024U,
                                            &raw_meta, &raw_meta_length, error) &&
                        vr_publish_meta_normalize_json(raw_meta, raw_meta_length,
                                                       &normalized_meta, error);
                free(raw_meta);
                free(normalized_meta);
                if (!valid) return false;
            } else if (!validate_sau_meta(doc, selected_meta, platform, error)) {
                return false;
            }
        } else if (strcmp(platform, "bilibili") != 0) {
            return invalid(error, "explicit SAU metadata required for after_render");
        }
    }
    if (mode_node != NULL && !vr_json_value_is_null(doc, mode_node)) {
        const char *mode;
        size_t mode_length;
        bool has_bilibili = requested_platform("bilibili", sizeof("bilibili") - 1U,
                                               platforms, platform_count);
        if (!vr_json_value_is_string(doc, mode_node, &mode, &mode_length))
            return invalid(error, "invalid after_render PublishAllRequest");
        if (!has_bilibili) return invalid(error, "typeid_mode requires Bilibili");
        if (!platform_is(mode, mode_length, "meta") &&
            !platform_is(mode, mode_length, "bilibili_predict") &&
            !platform_is(mode, mode_length, "ai_summary"))
            return invalid(error, "unsupported after_render typeid_mode");
    }
    return vr_json_value_write(doc, payload, 2U * 1024U * 1024U,
                               serialized, &serialized_length, error);
}

static bool parse_options(const vr_json_document *doc, vr_json_value input,
                           const option_field fields[], size_t count, const char *name,
                           vr_json_document *out, vr_error *error) {
    if (input == NULL) return true;
    if (!vr_json_value_is_object(doc, input)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "%s must be an object", name);
        return false;
    }
    for (size_t i = 0U; i < vr_json_value_size(doc, input); ++i) {
        const char *key;
        size_t length;
        vr_json_value node;
        if (!vr_json_object_entry_at(doc, input, i, &key, &length, &node)) return false;
        const option_field *field = NULL;
        for (size_t j = 0U; j < count; ++j) {
            if (strlen(fields[j].input) == length && memcmp(fields[j].input, key, length) == 0) {
                field = &fields[j];
                break;
            }
        }
        if (field == NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "%s.%.80s is unsupported by native Rust subtitle jobs", name, key);
            return false;
        }
        if (field->output == NULL) {
            const char *glossary = string(doc, node);
            if (!vr_json_value_is_null(doc, node) && (glossary == NULL || *glossary != '\0'))
                return invalid(error, "explicit glossary_id requires the unported translation adapter");
            continue;
        }
        if (vr_json_value_is_null(doc, node)) {
            if (!vr_json_object_remove(out, field->output, error)) return false;
            continue;
        }
        bool flag;
        int64_t number;
        bool typed = false;
        switch (field->type) {
            case STRING: typed = string(doc, node) != NULL; break;
            case BOOLEAN: typed = vr_json_value_is_bool(doc, node, &flag); break;
            case INTEGER:
                typed = vr_json_value_i64(doc, node, &number) &&
                        number >= field->min && number <= field->max;
                break;
        }
        if (!typed) return invalid(error, "invalid subtitle job field types or limits");
        if (!vr_json_object_copy_value(out, field->output, doc, node, error)) return false;
    }
    return true;
}

static bool parse_policy(vr_subtitle_request *request,vr_json_value root,bool standalone,vr_error *error) {
    static const char *const artifacts_fields[] = {"source_segments_key", "final_subtitle_segments_key"};
    static const char *const selective_fields[] = {"indices", "base_translated_segments_key", "translation_context_key"};
    static const char *const after_fields[] = {"publish", "publish_payload", "payload", "runtime_profile"};
    const vr_json_document *doc = request->document;
    vr_json_value value = optional(doc, root, "runtime_profile");
    request->explicit_profile = value != NULL;
    if (value != NULL && !vr_json_value_is_bool(doc, value, &request->automatic))
        return invalid(error, "runtime_profile must be boolean or null");
    value = vr_json_object_get_value(doc, root, "resume");
    if (value != NULL && !vr_json_value_is_bool(doc, value, &request->resume))
        return invalid(error, "invalid subtitle job field types or limits");

    vr_json_value selective = optional(doc, root, "selective_retranslate");
    if (selective != NULL) {
        if(standalone&&vr_json_value_is_object(doc,selective)&&vr_json_value_size(doc,selective)!=0U&&
           request->explicit_profile&&request->automatic)
            return invalid(error,"native selective retranslation freezes the prior source configuration; runtime_profile=true is not supported");
        if (!keys_allowed(doc, selective, selective_fields, COUNT(selective_fields),
                          "selective_retranslate", error)) return false;
        request->selective = vr_json_value_size(doc, selective) != 0U;
    }
    if (request->selective) {
        if (request->explicit_profile && request->automatic)
            return invalid(error, "native selective retranslation freezes the prior source configuration; runtime_profile=true is not supported");
        request->selective_indices = optional(doc, selective, "indices");
        if (!vr_json_value_is_array(doc, request->selective_indices))
            return invalid(error, "selective indices required");
        vr_json_value base = optional(doc, selective, "base_translated_segments_key");
        if (base != NULL) {
            request->base_segments_key = string(doc, base);
            if (request->base_segments_key == NULL) {
                if(!standalone)return invalid(error,"base snapshot key must be string");
                request->standalone_invalid_base=true;
            }
        }
        vr_json_value context = optional(doc, selective, "translation_context_key");
        const char *context_key = string(doc, context);
        if (context != NULL && (context_key == NULL || *context_key != '\0'))
            return invalid(error, "legacy separate translation context is not supported; use native aligned snapshot");
    }
    vr_json_value artifacts = optional(doc, root, "artifacts");
    if (artifacts != NULL) {
        if (!keys_allowed(doc, artifacts, artifacts_fields, COUNT(artifacts_fields),
                          "artifacts", error)) return false;
        if (vr_json_value_size(doc, artifacts) != 0U && !request->resume && !request->selective)
            return invalid(error, "legacy artifacts require resume=true");
        const char **slots[] = {&request->source_key, &request->final_key};
        for (size_t i = 0U; i < COUNT(artifacts_fields); ++i) {
            vr_json_value key = optional(doc, artifacts, artifacts_fields[i]);
            if (key == NULL) continue;
            const char *text = string(doc, key);
            if (request->selective) {
                if (text == NULL || !vr_json_values_equal(doc, key,
                        optional(doc, selective, "base_translated_segments_key")))
                    return invalid(error, "selective artifacts must match the single native aligned snapshot");
            } else if (text == NULL || *text == '\0') {
                return invalid(error, "legacy artifact key must be a nonempty string");
            }
            *slots[i] = text;
        }
    }

    vr_json_value after = optional(doc, root, "after_render");
    if (after == NULL) return true;
    if (!keys_allowed(doc, after, after_fields, COUNT(after_fields), "after_render", error))
        return false;
    bool use_profile = false;
    value = vr_json_object_get_value(doc, after, "publish");
    vr_json_value profile = vr_json_object_get_value(doc, after, "runtime_profile");
    if ((value != NULL && !vr_json_value_is_bool(doc, value, &request->after_render)) ||
        (profile != NULL && !vr_json_value_is_bool(doc, profile, &use_profile)))
        return invalid(error, "after_render flags must be boolean");
    vr_json_value explicit = optional(doc, after, "publish_payload");
    vr_json_value alias = optional(doc, after, "payload");
    if (explicit != NULL && alias != NULL && !vr_json_values_equal(doc, explicit, alias))
        return invalid(error, "conflicting after_render payload aliases");
    vr_json_value payload = explicit != NULL ? explicit : alias;
    request->explicit_publish = payload != NULL &&
        (!vr_json_value_is_object(doc, payload) || vr_json_value_size(doc, payload) != 0U);
    if (request->after_render && request->selective)
        return invalid(error, "selective retranslation cannot automatically publish");
    if (request->explicit_publish && !request->after_render)
        return invalid(error, "disabled after_render cannot carry a publication payload");
    if (request->explicit_publish && use_profile)
        return invalid(error, "explicit after_render payload and runtime profile are mutually exclusive");
    if (request->explicit_publish && !vr_json_value_is_object(doc, payload))
        return invalid(error, "invalid after_render PublishAllRequest");
    if (request->after_render && !request->explicit_publish && !use_profile)
        return invalid(error, "after_render publish requires explicit payload or runtime_profile=true");
    if (request->explicit_publish &&
        !(standalone ? standalone_publish_payload(doc,payload,&request->after_render_publish_json,error)
                     : validate_after_render_publish(doc,payload,&request->after_render_publish_json,error)))
        return false;
    return true;
}

static bool read_request(const char *body,size_t length,vr_subtitle_request *request,bool standalone,vr_error *error) {
    static const char *const fields[] = {"task_id", "runtime_profile", "resume", "prefer_youtube_subtitles",
        "youtube_subtitle_mode", "input", "asr", "translate", "output", "artifacts",
        "selective_retranslate", "output_prefix", "after_render"};
    static const char *const input_fields[] = {"type", "key"};
    static const char *const modes[] = {"off", "target", "auto_source"};
    static const char *const engines[] = {"auto", "openvino", "cuda-whisper", "auto-local", "cloudflare-workers-ai"};
    static const char *const output_fields[] = {"formats", "render"};
    static const option_field asr_fields[] = {
        {"engine", "asr_engine", STRING, 0, 0}, {"language", "asr_language", STRING, 0, 0},
        {"model", "asr_model", STRING, 0, 0}
    };
    static const option_field translation_fields[] = {
        {"enabled", "translate_enabled", BOOLEAN, 0, 0}, {"target_lang", "target_lang", STRING, 0, 0},
        {"provider", "translate_provider", STRING, 0, 0}, {"style", "translate_style", STRING, 0, 0},
        {"bilingual", "bilingual", BOOLEAN, 0, 0}, {"batch_size", "translate_batch_size", INTEGER, INT32_MIN, INT32_MAX},
        {"enable_summary", "translate_enable_summary", BOOLEAN, 0, 0}, {"glossary_id", NULL, STRING, 0, 0}
    };
    static const option_field render_fields[] = {
        {"burn_in", "burn_in", BOOLEAN, 0, 0}, {"soft_sub", "soft_sub", BOOLEAN, 0, 0},
        {"use_intel_gpu", "use_intel_gpu", BOOLEAN, 0, 0}, {"ass_style", "ass_style", STRING, 0, 0},
        {"video_codec", "video_codec", STRING, 0, 0}, {"video_preset", "video_preset", STRING, 0, 0},
        {"video_crf", "video_crf", INTEGER, 0, UINT8_MAX},
        {"primary_font_scale_percent", "primary_font_scale_percent", INTEGER, 0, UINT32_MAX},
        {"secondary_font_scale_percent", "secondary_font_scale_percent", INTEGER, 0, UINT32_MAX}
    };
    static const char subtitle_defaults[] = "{\"asr_engine\":\"auto\",\"asr_language\":\"auto\","
        "\"translate_enabled\":false,\"translate_provider\":\"mock\",\"target_lang\":\"zh\","
        "\"translate_style\":\"口语自然\",\"bilingual\":false,\"formats\":[\"srt\"]}";
    static const char render_defaults[] = "{\"burn_in\":false,\"soft_sub\":false,"
        "\"ass_style\":\"clean_white\",\"video_codec\":\"av1\",\"use_intel_gpu\":false}";
    vr_json_document *subtitle = NULL, *render = NULL;
    bool okay = false;
    size_t n = 0U;
    const char *value;
    if (!vr_json_parse(body, length, 2U * 1024U * 1024U, &request->document, error)) return false;
    const vr_json_document *doc = request->document;
    vr_json_value root = vr_json_root_value(doc);
    if (!keys_allowed(doc, root, fields, COUNT(fields), "subtitle job", error)) return false;
    if (!vr_json_object_string(doc, "task_id", &value, &n) ||
        !vr_subtitle_uuid(value, n, request->task_id)) return invalid(error, "task_id must be UUID");
    if (!parse_policy(request,root,standalone,error)) return false;
    vr_json_value prefix = vr_json_object_get_value(doc, root, "output_prefix");
    if (prefix != NULL) {
        char expected[43];
        (void)snprintf(expected, sizeof(expected), "sub/%s/", request->task_id);
        const char *text = string(doc, prefix);
        if (text == NULL) return invalid(error, "output_prefix must be a string");
        if (*text != '\0' && strcmp(text, expected) != 0)
            return invalid(error, "output_prefix must be empty or the original task-owned sub/<task_id>/ prefix");
    }
    vr_json_value input = vr_json_object_get_value(doc, root, "input");
    if (input == NULL) return invalid(error, "input is required");
    if (!keys_allowed(doc, input, input_fields, COUNT(input_fields), "input", error)) return false;
    vr_json_value type = vr_json_object_get_value(doc, input, "type");
    if (type != NULL) {
        value = string(doc, type);
        if (value == NULL) return invalid(error, "input.type must be a string");
        if (strcmp(value, "storage") != 0) return invalid(error, "only V2-owned storage input is supported");
    }
    request->raw_key = string(doc, optional(doc, input, "key"));
    if (request->raw_key == NULL || !owned_key(request->raw_key, strlen(request->raw_key), request->task_id))
        return invalid(error, "input.key must reference a task-owned storage object");

    bool prefer = true;
    vr_json_value prefer_node = vr_json_object_get_value(doc, root, "prefer_youtube_subtitles");
    if (prefer_node != NULL && !vr_json_value_is_bool(doc, prefer_node, &prefer))
        return invalid(error, "prefer_youtube_subtitles must be boolean");
    char normalized[16];
    const char *mode = prefer ? "target" : "off";
    vr_json_value mode_node = vr_json_object_get_value(doc, root, "youtube_subtitle_mode");
    if (mode_node != NULL) {
        value = string(doc, mode_node);
        if (value == NULL) return invalid(error, "youtube_subtitle_mode must be a string");
        size_t start, end;
        trim(value, strlen(value), &start, &end);
        if (end > start) {
            if (end - start >= sizeof(normalized))
                return invalid(error, "youtube_subtitle_mode must be off, target or auto_source");
            for (size_t i = start; i < end; ++i) {
                char c = value[i];
                normalized[i - start] = c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
            }
            normalized[end - start] = '\0';
            if (!one_of(normalized, modes, COUNT(modes)))
                return invalid(error, "youtube_subtitle_mode must be off, target or auto_source");
            mode = normalized;
        }
    }
    if (!vr_json_parse(subtitle_defaults, sizeof(subtitle_defaults) - 1U, 1024U, &subtitle, error) ||
        !vr_json_parse(render_defaults, sizeof(render_defaults) - 1U, 1024U, &render, error) ||
        !parse_options(doc, optional(doc, root, "asr"), asr_fields, COUNT(asr_fields), "asr", subtitle, error) ||
        !parse_options(doc, optional(doc, root, "translate"), translation_fields, COUNT(translation_fields), "translate", subtitle, error)) goto done;
    vr_json_value output = optional(doc, root, "output");
    if (output != NULL) {
        if (!keys_allowed(doc, output, output_fields, COUNT(output_fields), "output", error)) goto done;
        vr_json_value formats = vr_json_object_get_value(doc, output, "formats");
        if (formats != NULL) {
            if (vr_json_value_is_null(doc, formats)) {
                if (!vr_json_object_remove(subtitle, "formats", error)) goto done;
            } else {
                if (!vr_json_value_is_array(doc, formats)) {
                    invalid(error, "invalid subtitle job field types or limits");
                    goto done;
                }
                for (size_t i = 0U; i < vr_json_value_size(doc, formats); ++i) {
                    const char *format = string(doc, vr_json_array_get_value(doc, formats, i));
                    if (format == NULL || (strcmp(format, "srt") != 0 && strcmp(format, "ass") != 0)) {
                        invalid(error, format == NULL ? "invalid subtitle job field types or limits" :
                                "only srt and ass subtitle formats supported by V2");
                        goto done;
                    }
                }
                if (!vr_json_object_copy_value(subtitle, "formats", doc, formats, error)) goto done;
            }
        }
        if (!parse_options(doc, optional(doc, output, "render"), render_fields, COUNT(render_fields),
                           "output.render", render, error)) goto done;
    }
    int64_t size;
    if (vr_json_object_i64(subtitle, "translate_batch_size", &size) && (size < 1 || size > 50)) {
        invalid(error, "translation batch size must be 1..50");
        goto done;
    }
    const char *engine = NULL;
    bool has_engine = vr_json_object_string(subtitle, "asr_engine", &engine, &n);
    if ((has_engine && !one_of(engine, engines, COUNT(engines))) ||
        (vr_json_object_has(subtitle, "asr_model") && (!has_engine || strcmp(engine, "auto") == 0))) {
        invalid(error, "selected legacy subtitle source, engine, summary or automatic publish option has no native V2 equivalent");
        goto done;
    }
    const char *scales[] = {"primary_font_scale_percent", "secondary_font_scale_percent"};
    for (size_t i = 0U; i < COUNT(scales); ++i) {
        if (vr_json_object_i64(render, scales[i], &size) && (size < 25 || size > 300)) {
            invalid(error, "subtitle font scales must be 25..300");
            goto done;
        }
    }
    if (vr_json_object_string(render, "video_codec", &value, &n) &&
        strcmp(value, "h264") != 0 && strcmp(value, "av1") != 0) {
        invalid(error, "V2 supports only h264 or av1 render codec");
        goto done;
    }
    if (!vr_json_object_set_string(subtitle, "youtube_subtitle_mode", mode, strlen(mode), error) ||
        !vr_json_object_set_bool(subtitle, "prefer_youtube_subtitles", strcmp(mode, "off") != 0, error) ||
        (request->resume && !vr_json_object_set_bool(subtitle, "resume", true, error)) ||
        !vr_json_write(subtitle, &request->subtitle, &n, error) ||
        !vr_json_write(render, &request->render, &n, error)) goto done;
    okay = true;
done:
    vr_json_document_free(subtitle);
    vr_json_document_free(render);
    return okay;
}

bool vr_subtitle_read_request(const char *body,size_t length,vr_subtitle_request *request,vr_error *error) {
    return read_request(body,length,request,false,error);
}
bool vr_subtitle_read_standalone_request(const char *body,size_t length,vr_subtitle_request *request,vr_error *error) {
    return read_request(body,length,request,true,error);
}

void vr_subtitle_request_free(vr_subtitle_request *request) {
    vr_json_document_free(request->document);
    free(request->subtitle);
    free(request->render);
    free(request->after_render_publish_json);
}

bool vr_subtitle_validate_after_render_draft(const char *raw,size_t length,char **normalized,vr_error *error){
    if(!normalized)return invalid(error,"invalid after_render PublishAllRequest");
    *normalized=NULL;vr_json_document *doc=NULL;
    bool ok=raw&&length&&length<=2U*1024U*1024U&&vr_json_parse(raw,length,2U*1024U*1024U,&doc,error)&&
        standalone_publish_payload(doc,vr_json_root_value(doc),normalized,error);
    vr_json_document_free(doc);return ok;
}
