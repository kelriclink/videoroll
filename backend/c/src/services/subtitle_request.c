#include "subtitle_request.h"

#include "videoroll/storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unicode/uchar.h>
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

static bool parse_policy(vr_subtitle_request *request, vr_json_value root, vr_error *error) {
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
            if (request->base_segments_key == NULL)
                return invalid(error, "base snapshot key must be string");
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
    return true;
}

bool vr_subtitle_read_request(const char *body, size_t length,
                              vr_subtitle_request *request, vr_error *error) {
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
    if (!parse_policy(request, root, error)) return false;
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

void vr_subtitle_request_free(vr_subtitle_request *request) {
    vr_json_document_free(request->document);
    free(request->subtitle);
    free(request->render);
}
