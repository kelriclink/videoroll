#define _POSIX_C_SOURCE 200809L

#include "videoroll/publish_meta.h"

#include "videoroll/crypto.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/storage.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define VR_PUBLISH_META_MAX_BYTES (64U * 1024U)
#define VR_PUBLISH_META_INPUT_LIMIT (2U * 1024U * 1024U)
#define VR_PUBLISH_META_MAX_DESC_UNITS 1800U

typedef struct {
    const char *value;
    size_t length;
} vr_meta_tag;

static bool string_info(const char *value, size_t length, size_t *characters,
                        size_t *description_units, bool *has_control) {
    int32_t offset = 0;
    size_t count = 0U;
    size_t units = 0U;
    bool control = false;
    if (value == NULL || length > (size_t)INT32_MAX) return false;
    while (offset < (int32_t)length) {
        UChar32 codepoint;
        U8_NEXT((const uint8_t *)value, offset, (int32_t)length, codepoint);
        if (codepoint < 0) return false;
        ++count;
        units += codepoint <= 0x7f ? 1U : 2U;
        if (u_iscntrl(codepoint)) control = true;
    }
    if (characters != NULL) *characters = count;
    if (description_units != NULL) *description_units = units;
    if (has_control != NULL) *has_control = control;
    return true;
}

static bool trimmed_view(const char *value, size_t length, const char **trimmed,
                         size_t *trimmed_length) {
    size_t start;
    if (value == NULL || trimmed == NULL || trimmed_length == NULL ||
        !vr_management_trim_unicode_space(value, length, &start, trimmed_length)) return false;
    *trimmed = value + start;
    return true;
}

static bool key_has_forbidden_name(const char *key, size_t length) {
    static const char *const names[] = {
        "password", "cookie", "api_key", "authorization", "secret", "credential"
    };
    size_t offset;
    size_t name;
    for (name = 0U; name < sizeof(names) / sizeof(names[0]); ++name) {
        const size_t needle_length = strlen(names[name]);
        if (needle_length > length) continue;
        for (offset = 0U; offset + needle_length <= length; ++offset) {
            if (strncasecmp(key + offset, names[name], needle_length) == 0) return true;
        }
    }
    return false;
}

static bool validate_keys_and_duplicates(const vr_json_document *document,
                                         vr_error *error) {
    const vr_json_value root = vr_json_root_value(document);
    const size_t count = vr_json_value_size(document, root);
    size_t index;
    for (index = 0U; index < count; ++index) {
        const char *key;
        size_t key_length;
        vr_json_value ignored;
        size_t prior;
        bool has_control = false;
        if (!vr_json_object_entry_at(document, root, index, &key, &key_length, &ignored) ||
            key_length > 128U || !string_info(key, key_length, NULL, NULL, &has_control) ||
            has_control || key_has_forbidden_name(key, key_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish metadata field");
            return false;
        }
        for (prior = 0U; prior < index; ++prior) {
            const char *earlier;
            size_t earlier_length;
            vr_json_value earlier_value;
            if (!vr_json_object_entry_at(document, root, prior, &earlier, &earlier_length,
                                         &earlier_value)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish metadata object");
                return false;
            }
            if (key_length == earlier_length && memcmp(key, earlier, key_length) == 0) {
                /* serde_json keeps the last duplicate; rejecting duplicates avoids ambiguous C reads. */
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "duplicate publish metadata field");
                return false;
            }
        }
    }
    return true;
}

static bool tag_append(vr_meta_tag tags[10], size_t *count, const char *value,
                       size_t length, vr_error *error) {
    const char *trimmed;
    size_t trimmed_length;
    size_t characters;
    size_t index;
    if (!trimmed_view(value, length, &trimmed, &trimmed_length) ||
        !string_info(trimmed, trimmed_length, &characters, NULL, NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Bilibili tag string");
        return false;
    }
    if (trimmed_length == 0U) return true;
    if (characters > 30U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "Bilibili tag longer than 30 characters");
        return false;
    }
    for (index = 0U; index < *count; ++index) {
        if (tags[index].length == trimmed_length &&
            memcmp(tags[index].value, trimmed, trimmed_length) == 0) return true;
    }
    if (*count >= 10U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Bilibili requires 1-10 tags");
        return false;
    }
    tags[*count].value = trimmed;
    tags[*count].length = trimmed_length;
    ++*count;
    return true;
}

static bool parse_tags(const vr_json_document *document, vr_json_value value,
                       vr_meta_tag tags[10], size_t *count, vr_error *error) {
    const char *raw;
    size_t raw_length;
    size_t index;
    *count = 0U;
    if (vr_json_value_is_string(document, value, &raw, &raw_length)) {
        size_t start = 0U;
        index = 0U;
        while (index < raw_length) {
            size_t delimiter = 0U;
            if (raw[index] == ',') delimiter = 1U;
            else if (index + 2U < raw_length &&
                     (unsigned char)raw[index] == 0xefU &&
                     (unsigned char)raw[index + 1U] == 0xbcU &&
                     (unsigned char)raw[index + 2U] == 0x8cU) delimiter = 3U;
            if (delimiter != 0U) {
                if (!tag_append(tags, count, raw + start, index - start, error)) return false;
                index += delimiter;
                start = index;
            } else {
                UChar32 character;
                int32_t next = (int32_t)index;
                U8_NEXT((const uint8_t *)raw, next, (int32_t)raw_length, character);
                if (character < 0) {
                    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Bilibili tag string");
                    return false;
                }
                index = (size_t)next;
            }
        }
        if (!tag_append(tags, count, raw + start, raw_length - start, error)) return false;
    } else if (vr_json_value_is_array(document, value)) {
        const size_t item_count = vr_json_value_size(document, value);
        for (index = 0U; index < item_count; ++index) {
            const char *item;
            size_t item_length;
            if (!vr_json_value_is_string(document,
                    vr_json_array_get_value(document, value, index), &item, &item_length)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "Bilibili tag must be a string");
                return false;
            }
            if (!tag_append(tags, count, item, item_length, error)) return false;
        }
    } else {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "Bilibili tags must be array or comma-separated string");
        return false;
    }
    if (*count == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Bilibili requires 1-10 tags");
        return false;
    }
    return true;
}

static bool clamp_description(const char *value, size_t length, char **result,
                              size_t *result_length, vr_error *error) {
    const char *trimmed;
    size_t trimmed_length;
    size_t units;
    size_t offset = 0U;
    size_t used = 0U;
    size_t kept = 0U;
    char *copy;
    if (!trimmed_view(value, length, &trimmed, &trimmed_length) ||
        !string_info(trimmed, trimmed_length, NULL, &units, NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Bilibili description");
        return false;
    }
    if (units <= VR_PUBLISH_META_MAX_DESC_UNITS) {
        copy = malloc(trimmed_length + 1U);
        if (copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate Bilibili description");
            return false;
        }
        memcpy(copy, trimmed, trimmed_length);
        copy[trimmed_length] = '\0';
        *result = copy;
        *result_length = trimmed_length;
        return true;
    }
    while (offset < trimmed_length) {
        UChar32 character;
        int32_t next = (int32_t)offset;
        size_t cost;
        U8_NEXT((const uint8_t *)trimmed, next, (int32_t)trimmed_length, character);
        if (character < 0) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Bilibili description");
            return false;
        }
        cost = character <= 0x7f ? 1U : 2U;
        if (used + cost > VR_PUBLISH_META_MAX_DESC_UNITS - 2U) break;
        used += cost;
        offset = (size_t)next;
        kept = offset;
    }
    {
        size_t start;
        size_t trim_length;
        if (!vr_management_trim_unicode_space(trimmed, kept, &start, &trim_length)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Bilibili description");
            return false;
        }
        copy = malloc(trim_length + 4U);
        if (copy == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate Bilibili description");
            return false;
        }
        memcpy(copy, trimmed + start, trim_length);
        memcpy(copy + trim_length, "…", 3U);
        copy[trim_length + 3U] = '\0';
        *result = copy;
        *result_length = trim_length + 3U;
    }
    return true;
}

static bool valid_optional_positive_id(const vr_json_document *document,
                                       vr_json_value root, const char *name,
                                       vr_error *error) {
    vr_json_value value = vr_json_object_get_value(document, root, name);
    int64_t id;
    if (value == NULL || vr_json_value_is_null(document, value)) return true;
    if (!vr_json_value_i64(document, value, &id) || id <= 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "%s must be a positive ID (platform eligibility not yet verified)", name);
        return false;
    }
    return true;
}

static bool extra_string_limit(const vr_json_document *document, vr_json_value value,
                               size_t limit) {
    const char *text;
    size_t length;
    size_t characters;
    return vr_json_value_is_string(document, value, &text, &length) &&
           string_info(text, length, &characters, NULL, NULL) && characters <= limit;
}

static bool validate_archive_meta(const vr_json_document *document, vr_error *error) {
    static const char *const known[] = {
        "title", "desc", "typeid", "tags", "copyright", "source", "cover",
        "topic_id", "mission_id", "activity_name", "dynamic", "neutral_mark", "dtime",
        "desc_v2", "subtitle", "up_selection_reply", "up_close_reply", "up_close_danmu",
        "up_close_danmaku", "desc_format_id", "recreate", "interactive", "act_reserve_create",
        "no_disturbance", "no_reprint", "dolby", "lossless_music", "is_only_self", "web_os",
        "is_360", "human_type2"
    };
    const vr_json_value root = vr_json_root_value(document);
    const size_t count = vr_json_value_size(document, root);
    size_t index;
    for (index = 0U; index < count; ++index) {
        const char *key;
        size_t key_length;
        vr_json_value value;
        bool found = false;
        size_t known_index;
        if (!vr_json_object_entry_at(document, root, index, &key, &key_length, &value)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid native Bilibili metadata");
            return false;
        }
        for (known_index = 0U; known_index < sizeof(known) / sizeof(known[0]); ++known_index) {
            const size_t candidate_length = strlen(known[known_index]);
            if (candidate_length == key_length && memcmp(key, known[known_index], key_length) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "Bilibili metadata field is unsupported or invalid in native publisher");
            return false;
        }
        if (key_length == 4U && memcmp(key, "desc", 4U) == 0) {
            const char *text;
            size_t length;
            if (!vr_json_value_is_string(document, value, &text, &length)) goto invalid;
        } else if (key_length == 5U && memcmp(key, "cover", 5U) == 0) {
            const char *text;
            size_t length;
            if (!vr_json_value_is_string(document, value, &text, &length)) goto invalid;
        } else if (key_length == 13U && memcmp(key, "activity_name", 13U) == 0) {
            if (!extra_string_limit(document, value, 120U)) goto invalid;
        } else if (key_length == 7U && memcmp(key, "dynamic", 7U) == 0) {
            if (!extra_string_limit(document, value, 2000U)) goto invalid;
        } else if (key_length == 12U && memcmp(key, "neutral_mark", 12U) == 0) {
            if (!vr_json_value_is_null(document, value) && !extra_string_limit(document, value, 2000U)) goto invalid;
        } else if (key_length == 5U && memcmp(key, "dtime", 5U) == 0) {
            int64_t integer;
            if (!vr_json_value_is_null(document, value) &&
                (!vr_json_value_i64(document, value, &integer) || integer <= 0)) goto invalid;
        } else if (key_length == 7U && memcmp(key, "desc_v2", 7U) == 0) {
            if (!vr_json_value_is_null(document, value) &&
                !vr_json_value_is_array(document, value) &&
                !vr_json_value_is_object(document, value)) goto invalid;
        } else if (key_length == 8U && memcmp(key, "subtitle", 8U) == 0) {
            const vr_json_value open = vr_json_object_get_value(document, value, "open");
            const vr_json_value language = vr_json_object_get_value(document, value, "lan");
            int64_t opened;
            const char *text;
            size_t text_length;
            if (!vr_json_value_is_object(document, value) ||
                vr_json_value_size(document, value) != 2U ||
                !vr_json_value_i64(document, open, &opened) || (opened != 0 && opened != 1) ||
                !vr_json_value_is_string(document, language, &text, &text_length) || text_length > 32U)
                goto invalid;
        } else if ((key_length == 18U && memcmp(key, "up_selection_reply", 18U) == 0) ||
                   (key_length == 14U && memcmp(key, "up_close_reply", 14U) == 0) ||
                   (key_length == 14U && memcmp(key, "up_close_danmu", 14U) == 0) ||
                   (key_length == 16U && memcmp(key, "up_close_danmaku", 16U) == 0)) {
            bool boolean;
            if (!vr_json_value_is_bool(document, value, &boolean)) goto invalid;
        } else if (key_length == 14U && memcmp(key, "desc_format_id", 14U) == 0) {
            int64_t integer;
            if (!vr_json_value_i64(document, value, &integer) || integer != 9999) goto invalid;
        } else if (key_length == 8U && memcmp(key, "recreate", 8U) == 0) {
            int64_t integer;
            if (!vr_json_value_i64(document, value, &integer) || (integer != -1 && integer != 1)) goto invalid;
        } else if ((key_length == 11U && memcmp(key, "interactive", 11U) == 0) ||
                   (key_length == 18U && memcmp(key, "act_reserve_create", 18U) == 0) ||
                   (key_length == 14U && memcmp(key, "no_disturbance", 14U) == 0) ||
                   (key_length == 10U && memcmp(key, "no_reprint", 10U) == 0) ||
                   (key_length == 5U && memcmp(key, "dolby", 5U) == 0) ||
                   (key_length == 14U && memcmp(key, "lossless_music", 14U) == 0) ||
                   (key_length == 12U && memcmp(key, "is_only_self", 12U) == 0)) {
            int64_t integer;
            if (!vr_json_value_is_null(document, value) &&
                (!vr_json_value_i64(document, value, &integer) || (integer != 0 && integer != 1))) goto invalid;
        } else if (key_length == 6U && memcmp(key, "web_os", 6U) == 0) {
            int64_t integer;
            if (!vr_json_value_i64(document, value, &integer) || integer < 1 || integer > 3) goto invalid;
        } else if (key_length == 6U && memcmp(key, "is_360", 6U) == 0) {
            int64_t integer;
            if (!vr_json_value_is_null(document, value) &&
                (!vr_json_value_i64(document, value, &integer) || (integer != -1 && integer != 1))) goto invalid;
        } else if (key_length == 11U && memcmp(key, "human_type2", 11U) == 0) {
            int64_t integer;
            if (!vr_json_value_is_null(document, value) &&
                (!vr_json_value_i64(document, value, &integer) || integer < 0)) goto invalid;
        }
    }
    return true;
invalid:
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                 "Bilibili metadata field is unsupported or invalid in native publisher");
    return false;
}

static bool normalize_meta(vr_json_document *document, char **compact,
                           size_t *compact_length, char **pretty,
                           size_t *pretty_length, vr_error *error) {
    const vr_json_value original_root = vr_json_root_value(document);
    vr_json_value title_node;
    vr_json_value id_node;
    vr_json_value tags_node;
    vr_json_value source_node;
    vr_json_value desc_node;
    const char *title_raw = "";
    const char *title;
    size_t title_raw_length = 0U;
    size_t title_length = 0U;
    size_t title_count;
    uint64_t type_id;
    uint64_t copyright = 1U;
    vr_meta_tag tags[10] = {{0}};
    size_t tag_count = 0U;
    const char *source_raw = "";
    const char *source;
    size_t source_raw_length = 0U;
    size_t source_length = 0U;
    const char *desc_raw = "";
    size_t desc_raw_length = 0U;
    char *desc = NULL;
    size_t desc_length = 0U;
    const char *tag_values[10];
    size_t tag_lengths[10];
    size_t index;
    vr_json_document *subtitle_default = NULL;
    vr_json_document *readback = NULL;
    char *serialized = NULL;
    size_t serialized_length = 0U;
    bool okay = false;
    title_node = vr_json_object_get_value(document, original_root, "title");
    if (title_node != NULL) (void)vr_json_value_is_string(document, title_node, &title_raw, &title_raw_length);
    if (!trimmed_view(title_raw, title_raw_length, &title, &title_length) ||
        !string_info(title, title_length, &title_count, NULL, NULL) ||
        title_count == 0U || title_count > 80U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "Bilibili title must contain 1-80 characters");
        goto done;
    }
    id_node = vr_json_object_get_value(document, original_root, "typeid");
    if (id_node == NULL) id_node = vr_json_object_get_value(document, original_root, "tid");
    if (id_node == NULL || !vr_json_value_u64(document, id_node, &type_id)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Bilibili typeid is required");
        goto done;
    }
    if (type_id == 0U || type_id > UINT32_MAX) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Bilibili typeid must be positive");
        goto done;
    }
    tags_node = vr_json_object_get_value(document, original_root, "tags");
    if (tags_node == NULL) tags_node = vr_json_object_get_value(document, original_root, "tag");
    if (tags_node == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Bilibili tags missing");
        goto done;
    }
    if (!parse_tags(document, tags_node, tags, &tag_count, error)) goto done;
    {
        const vr_json_value copyright_node = vr_json_object_get_value(document, original_root, "copyright");
        if (copyright_node != NULL) (void)vr_json_value_u64(document, copyright_node, &copyright);
    }
    if (copyright != 1U && copyright != 2U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "Bilibili copyright must be 1 or 2");
        goto done;
    }
    source_node = vr_json_object_get_value(document, original_root, "source");
    if (source_node != NULL) (void)vr_json_value_is_string(document, source_node, &source_raw, &source_raw_length);
    if (!trimmed_view(source_raw, source_raw_length, &source, &source_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid Bilibili source attribution");
        goto done;
    }
    if (copyright == 2U && source_length == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "reposted video requires source attribution");
        goto done;
    }
    if (!valid_optional_positive_id(document, original_root, "topic_id", error) ||
        !valid_optional_positive_id(document, original_root, "mission_id", error)) goto done;
    desc_node = vr_json_object_get_value(document, original_root, "desc");
    if (desc_node != NULL) (void)vr_json_value_is_string(document, desc_node, &desc_raw, &desc_raw_length);
    if (!clamp_description(desc_raw, desc_raw_length, &desc, &desc_length, error)) goto done;
    if (!vr_json_object_set_string(document, "title", title, title_length, error) ||
        !vr_json_object_set_u64(document, "typeid", type_id, error)) goto done;
    for (index = 0U; index < tag_count; ++index) {
        tag_values[index] = tags[index].value;
        tag_lengths[index] = tags[index].length;
    }
    if (!vr_json_object_set_string_array(document, "tags", tag_values, tag_lengths,
                                         tag_count, error) ||
        !vr_json_object_set_u64(document, "copyright", copyright, error) ||
        !vr_json_object_set_string(document, "source", source, source_length, error) ||
        !vr_json_object_set_string(document, "desc", desc, desc_length, error) ||
        !vr_json_object_remove(document, "tid", error) ||
        !vr_json_object_remove(document, "tag", error)) goto done;
    if (!vr_json_object_has(document, "dynamic") &&
        !vr_json_object_set_string(document, "dynamic", "", 0U, error)) goto done;
    if (!vr_json_object_has(document, "desc_format_id") &&
        !vr_json_object_set_i64(document, "desc_format_id", 9999, error)) goto done;
    if (!vr_json_object_has(document, "no_reprint") &&
        !vr_json_object_set_i64(document, "no_reprint", 1, error)) goto done;
    if (!vr_json_object_has(document, "web_os") &&
        !vr_json_object_set_i64(document, "web_os", 3, error)) goto done;
    if (!vr_json_object_has(document, "subtitle")) {
        static const char subtitle_json[] = "{\"open\":0,\"lan\":\"\"}";
        if (!vr_json_parse(subtitle_json, sizeof(subtitle_json) - 1U, 64U,
                           &subtitle_default, error) ||
            !vr_json_object_copy_value(document, "subtitle", subtitle_default,
                                       vr_json_root_value(subtitle_default), error)) goto done;
    }
    if (!vr_json_write(document, &serialized, &serialized_length, error) ||
        !vr_json_parse(serialized, serialized_length, VR_PUBLISH_META_INPUT_LIMIT,
                       &readback, error) ||
        !validate_archive_meta(readback, error)) goto done;
    if (!vr_json_write_canonical(readback, VR_PUBLISH_META_MAX_BYTES,
                                 compact, compact_length, error)) {
        if (error != NULL && error->code == VR_ERROR_INVALID_ARGUMENT)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                         "publish metadata exceeds read budget");
        goto done;
    }
    if (!vr_json_write_pretty(document, pretty, pretty_length, error)) goto done;
    if (*pretty_length > VR_PUBLISH_META_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "publish metadata exceeds read budget");
        goto done;
    }
    okay = true;
done:
    free(desc);
    free(serialized);
    vr_json_document_free(subtitle_default);
    vr_json_document_free(readback);
    if (!okay) {
        free(*compact);
        *compact = NULL;
        *compact_length = 0U;
        free(*pretty);
        *pretty = NULL;
        *pretty_length = 0U;
    }
    return okay;
}

bool vr_publish_meta_normalize_json(const char *body, size_t body_length,
                                    char **normalized, vr_error *error) {
    vr_json_document *document = NULL;
    char *canonical = NULL;
    char *pretty = NULL;
    char *compact = NULL;
    size_t canonical_length = 0U;
    size_t pretty_length = 0U;
    size_t compact_length = 0U;
    bool okay = false;
    if (normalized != NULL) *normalized = NULL;
    if (error == NULL) return false;
    if (body == NULL || normalized == NULL || body_length > VR_PUBLISH_META_INPUT_LIMIT) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish metadata request");
        return false;
    }
    vr_error_clear(error);
    if (!vr_json_parse(body, body_length, VR_PUBLISH_META_INPUT_LIMIT, &document, error) ||
        !vr_json_root_is_object(document) ||
        !vr_json_write_canonical(document, VR_PUBLISH_META_INPUT_LIMIT,
                                 &canonical, &canonical_length, error)) {
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish_meta must be a JSON object");
        goto done;
    }
    if (canonical_length > VR_PUBLISH_META_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish_meta exceeds 64KiB");
        goto done;
    }
    vr_json_document_free(document);
    document = NULL;
    if (!vr_json_parse(canonical, canonical_length, VR_PUBLISH_META_MAX_BYTES,
                       &document, error) || !vr_json_root_is_object(document) ||
        !validate_keys_and_duplicates(document, error) ||
        !normalize_meta(document, &compact, &compact_length,
                        &pretty, &pretty_length, error)) {
        goto done;
    }
    if (pretty_length > VR_PUBLISH_META_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish metadata exceeds read budget");
        goto done;
    }
    *normalized = compact;
    compact = NULL;
    okay = true;
done:
    vr_json_document_free(document);
    free(canonical);
    free(pretty);
    free(compact);
    return okay;
}

static int error_status(const vr_error *error) {
    if (error == NULL) return 500;
    if (error->code == VR_ERROR_INVALID_ARGUMENT) return 400;
    if (error->code == VR_ERROR_NOT_FOUND) return 404;
    if (error->code == VR_ERROR_CONFLICT) return 409;
    return 500;
}

int vr_publish_meta_save(vr_db_pool *database, const char *storage_root,
                         const char *task_id, const char *body, size_t body_length,
                         char **response, vr_error *error) {
    static const char lock_task_sql[] =
        "SELECT upper(status::text) FROM tasks WHERE id=$1::uuid AND runtime_owner='rust' FOR UPDATE";
    static const char risky_job_sql[] =
        "SELECT EXISTS(SELECT 1 FROM vr2_jobs WHERE task_id=$1::uuid AND stage='publish' "
        "AND state IN ('pending','running','awaiting','unknown','succeeded'))";
    static const char clear_review_sql[] =
        "UPDATE tasks SET publish_review_fingerprint=NULL,publish_review_approved=NULL,"
        "publish_review_result=NULL,publish_review_checked_at=NULL WHERE id=$1::uuid AND runtime_owner='rust'";
    static const char update_meta_sql[] =
        "UPDATE tasks SET publish_meta_json=$2::jsonb,publish_meta_sha256=$3,"
        "publish_meta_revision=publish_meta_revision+1,publish_meta_updated_at=now() "
        "WHERE id=$1::uuid AND runtime_owner='rust'";
    vr_json_document *document = NULL;
    vr_db_transaction *transaction = NULL;
    vr_db_result *row = NULL;
    char *input_compact = NULL;
    size_t input_compact_length = 0U;
    char *compact = NULL;
    size_t compact_length = 0U;
    char *pretty = NULL;
    size_t pretty_length = 0U;
    char *response_json = NULL;
    unsigned char digest[32];
    char digest_text[65];
    char normalized_id[37];
    char storage_key[80];
    size_t index;
    int result_code = 500;
    bool committed;
    if (response != NULL) *response = NULL;
    if (database == NULL || storage_root == NULL || task_id == NULL || body == NULL ||
        response == NULL || error == NULL || body_length > VR_PUBLISH_META_INPUT_LIMIT) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid publish metadata request");
        return 400;
    }
    vr_error_clear(error);
    if (strlen(task_id) != 36U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid task ID");
        return 400;
    }
    for (index = 0U; index < 36U; ++index) {
        const char byte = task_id[index];
        normalized_id[index] = byte >= 'A' && byte <= 'F'
            ? (char)(byte - 'A' + 'a') : byte;
    }
    normalized_id[36] = '\0';
    if (snprintf(storage_key, sizeof(storage_key), "meta/%s/publish_meta.json", normalized_id) < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish metadata storage key failed");
        return 500;
    }
    if (!vr_json_parse(body, body_length, VR_PUBLISH_META_INPUT_LIMIT, &document, error) ||
        !vr_json_root_is_object(document)) {
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish_meta must be a JSON object");
        result_code = 400;
        goto done;
    }
    if (!vr_json_write_canonical(document, VR_PUBLISH_META_INPUT_LIMIT,
                                 &input_compact, &input_compact_length, error)) {
        result_code = 400;
        goto done;
    }
    if (input_compact_length > VR_PUBLISH_META_MAX_BYTES) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish_meta exceeds 64KiB");
        result_code = 400;
        goto done;
    }
    vr_json_document_free(document);
    document = NULL;
    if (!vr_json_parse(input_compact, input_compact_length,
                       VR_PUBLISH_META_MAX_BYTES, &document, error) ||
        !vr_json_root_is_object(document) || !validate_keys_and_duplicates(document, error)) {
        if (error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "publish_meta must be a JSON object");
        result_code = 400;
        goto done;
    }
    if (!normalize_meta(document, &compact, &compact_length, &pretty, &pretty_length, error)) {
        result_code = 400;
        goto done;
    }
    if (!vr_crypto_sha256((const unsigned char *)compact, compact_length, digest)) {
        vr_error_set(error, VR_ERROR_INTERNAL, "publish metadata digest failed");
        goto done;
    }
    for (index = 0U; index < sizeof(digest); ++index)
        (void)snprintf(digest_text + index * 2U, 3U, "%02x", digest[index]);
    digest_text[64] = '\0';
    if (!vr_db_transaction_begin(database, &transaction, error) ||
        !vr_db_transaction_query(transaction, lock_task_sql, 1,
                                 (const char *const[]){normalized_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) == 0U) {
        vr_error_set(error, VR_ERROR_NOT_FOUND, "V2 task not found");
        result_code = 404;
        goto done;
    }
    {
        const char *status = vr_db_result_value(row, 0U, 0U, NULL);
        if (status != NULL && (strcmp(status, "PUBLISHED") == 0 ||
                               strcmp(status, "PUBLISHING") == 0 ||
                               strcmp(status, "CANCELED") == 0)) {
            vr_error_set(error, VR_ERROR_CONFLICT,
                         "published, publishing or stopped task metadata is immutable");
            result_code = 409;
            goto done;
        }
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, risky_job_sql, 1,
                                 (const char *const[]){normalized_id}, &row, error)) goto done;
    if (vr_db_result_rows(row) != 1U ||
        strcmp(vr_db_result_value(row, 0U, 0U, NULL), "t") == 0) {
        vr_error_set(error, VR_ERROR_CONFLICT,
                     "publish job already queued, submitted or unresolved; metadata frozen");
        result_code = 409;
        goto done;
    }
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, clear_review_sql, 1,
                                 (const char *const[]){normalized_id}, &row, error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_db_transaction_query(transaction, update_meta_sql, 3,
                                 (const char *const[]){normalized_id, compact, digest_text},
                                 &row, error)) goto done;
    vr_db_result_free(row);
    row = NULL;
    if (!vr_storage_write_atomic(storage_root, storage_key, pretty, pretty_length, error)) goto done;
    {
        const size_t key_length = strlen(storage_key);
        const size_t total = key_length + compact_length + 64U;
        response_json = malloc(total);
        if (response_json == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate publish metadata response");
            goto done;
        }
        (void)snprintf(response_json, total,
                       "{\"stored\":true,\"key\":\"%s\",\"meta\":%s}",
                       storage_key, compact);
    }
    {
        vr_db_transaction *finished = transaction;
        transaction = NULL;
        committed = vr_db_transaction_commit(finished, error);
    }
    if (!committed) goto done;
    *response = response_json;
    response_json = NULL;
    result_code = 200;
done:
    vr_db_result_free(row);
    if (transaction != NULL) vr_db_transaction_rollback(transaction);
    vr_json_document_free(document);
    free(input_compact);
    free(compact);
    free(pretty);
    free(response_json);
    vr_crypto_clear(digest, sizeof(digest));
    return result_code == 500 && error->code != VR_ERROR_NONE ? error_status(error) : result_code;
}
