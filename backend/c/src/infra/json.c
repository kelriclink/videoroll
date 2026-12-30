#include "videoroll/json.h"

#include "yyjson.h"
#include "serde_number.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct vr_json_document {
    yyjson_doc *document;
    yyjson_mut_doc *mutable_document;
};

static bool make_mutable(vr_json_document *document, vr_error *error) {
    if (document == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON document must not be NULL");
        return false;
    }
    if (document->mutable_document == NULL) {
        document->mutable_document = yyjson_doc_mut_copy(document->document, NULL);
        if (document->mutable_document == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to create mutable JSON document");
            return false;
        }
    }
    return true;
}

static yyjson_mut_val *mutable_root(vr_json_document *document, vr_error *error) {
    if (!make_mutable(document, error)) {
        return NULL;
    }
    return yyjson_mut_doc_get_root(document->mutable_document);
}

bool vr_json_parse(const char *input, size_t input_length, size_t max_bytes,
                   vr_json_document **document, vr_error *error) {
    yyjson_read_err read_error = {0};
    vr_json_document *result;

    if (document == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON document output must not be NULL");
        return false;
    }
    *document = NULL;
    vr_error_clear(error);
    if (input == NULL || input_length == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON input must not be empty");
        return false;
    }
    if (max_bytes == 0U || input_length > max_bytes) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "JSON input exceeds the configured byte limit");
        return false;
    }

    result = calloc(1U, sizeof(*result));
    if (result == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate JSON document handle");
        return false;
    }
    result->document = yyjson_read_opts((char *)(void *)input, input_length, 0U, NULL, &read_error);
    if (result->document == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON at byte %zu: %s",
                     read_error.pos,
                     read_error.msg == NULL ? "parse error" : read_error.msg);
        free(result);
        return false;
    }
    *document = result;
    return true;
}

void vr_json_document_free(vr_json_document *document) {
    if (document == NULL) {
        return;
    }
    yyjson_doc_free(document->document);
    yyjson_mut_doc_free(document->mutable_document);
    free(document);
}

bool vr_json_root_is_object(const vr_json_document *document) {
    if (document == NULL) {
        return false;
    }
    return document->mutable_document != NULL
               ? yyjson_mut_is_obj(yyjson_mut_doc_get_root(document->mutable_document))
               : yyjson_is_obj(yyjson_doc_get_root(document->document));
}

bool vr_json_object_has(const vr_json_document *document, const char *key) {
    const yyjson_val *root;
    if (document == NULL || key == NULL) {
        return false;
    }
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *mutable = yyjson_mut_doc_get_root(document->mutable_document);
        return yyjson_mut_is_obj(mutable) && yyjson_mut_obj_get(mutable, key) != NULL;
    }
    root = yyjson_doc_get_root(document->document);
    return yyjson_is_obj(root) && yyjson_obj_get(root, key) != NULL;
}

bool vr_json_object_is_null(const vr_json_document *document, const char *key) {
    if (document == NULL || key == NULL) {
        return false;
    }
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *item;
        if (!yyjson_mut_is_obj(root)) {
            return false;
        }
        item = yyjson_mut_obj_get(root, key);
        return item != NULL && yyjson_mut_is_null(item);
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        const yyjson_val *item;
        if (!yyjson_is_obj(root)) {
            return false;
        }
        item = yyjson_obj_get(root, key);
        return item != NULL && yyjson_is_null(item);
    }
}

bool vr_json_object_has_only_field(const vr_json_document *document,
                                   const char *allowed_key) {
    if (document == NULL || allowed_key == NULL) {
        return false;
    }
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        size_t count;
        if (!yyjson_mut_is_obj(root)) return false;
        count = yyjson_mut_obj_size(root);
        return count <= 1U && (count == 0U || yyjson_mut_obj_get(root, allowed_key) != NULL);
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        size_t count;
        if (!yyjson_is_obj(root)) return false;
        count = yyjson_obj_size(root);
        return count <= 1U && (count == 0U || yyjson_obj_get(root, allowed_key) != NULL);
    }
}

size_t vr_json_object_key_count(const vr_json_document *document,const char *key) {
    if(document==NULL||document->mutable_document!=NULL||key==NULL)return 0U;
    const yyjson_val *root=yyjson_doc_get_root(document->document);
    yyjson_obj_iter iter;yyjson_val *item;
    if(!yyjson_is_obj(root)||!yyjson_obj_iter_init(root,&iter))return 0U;
    size_t length=strlen(key),matches=0U;
    while((item=yyjson_obj_iter_next(&iter))!=NULL){
        const char *name=yyjson_get_str(item);
        if(name&&yyjson_get_len(item)==length&&!memcmp(name,key,length))matches++;
    }
    return matches;
}

bool vr_json_object_has_only_keys(const vr_json_document *document,
                                  const char *const allowed_keys[],
                                  size_t allowed_key_count) {
    const yyjson_val *root;
    yyjson_obj_iter iterator;
    yyjson_val *key;

    if (document == NULL || (allowed_key_count != 0U && allowed_keys == NULL) ||
        document->mutable_document != NULL) {
        return false;
    }
    root = yyjson_doc_get_root(document->document);
    if (!yyjson_is_obj(root)) return false;
    if (!yyjson_obj_iter_init(root, &iterator)) return false;
    while ((key = yyjson_obj_iter_next(&iterator)) != NULL) {
        const char *name = yyjson_get_str(key);
        const size_t name_length = yyjson_get_len(key);
        size_t index;
        bool allowed = false;
        if (name == NULL) return false;
        for (index = 0U; index < allowed_key_count; ++index) {
            if (allowed_keys[index] != NULL && strlen(allowed_keys[index]) == name_length &&
                memcmp(allowed_keys[index], name, name_length) == 0) {
                allowed = true;
                break;
            }
        }
        if (!allowed) return false;
    }
    return true;
}

bool vr_json_object_i64(const vr_json_document *document, const char *key,
                        int64_t *value) {
    if (document == NULL || key == NULL || value == NULL) return false;
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *item;
        if (!yyjson_mut_is_obj(root)) return false;
        item = yyjson_mut_obj_get(root, key);
        if (yyjson_mut_is_sint(item)) {
            *value = yyjson_mut_get_sint(item);
            return true;
        }
        if (yyjson_mut_is_uint(item) && yyjson_mut_get_uint(item) <= (uint64_t)INT64_MAX) {
            *value = (int64_t)yyjson_mut_get_uint(item);
            return true;
        }
        return false;
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        const yyjson_val *item;
        if (!yyjson_is_obj(root)) return false;
        item = yyjson_obj_get(root, key);
        if (yyjson_is_sint(item)) {
            *value = yyjson_get_sint(item);
            return true;
        }
        if (yyjson_is_uint(item) && yyjson_get_uint(item) <= (uint64_t)INT64_MAX) {
            *value = (int64_t)yyjson_get_uint(item);
            return true;
        }
        return false;
    }
}

bool vr_json_object_u64(const vr_json_document *document, const char *key,
                        uint64_t *value) {
    if (document == NULL || key == NULL || value == NULL) return false;
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *item;
        if (!yyjson_mut_is_obj(root)) return false;
        item = yyjson_mut_obj_get(root, key);
        if (yyjson_mut_is_uint(item)) {
            *value = yyjson_mut_get_uint(item);
            return true;
        }
        if (yyjson_mut_is_sint(item) && yyjson_mut_get_sint(item) >= 0) {
            *value = (uint64_t)yyjson_mut_get_sint(item);
            return true;
        }
        return false;
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        const yyjson_val *item;
        if (!yyjson_is_obj(root)) return false;
        item = yyjson_obj_get(root, key);
        if (yyjson_is_uint(item)) {
            *value = yyjson_get_uint(item);
            return true;
        }
        if (yyjson_is_sint(item) && yyjson_get_sint(item) >= 0) {
            *value = (uint64_t)yyjson_get_sint(item);
            return true;
        }
        return false;
    }
}

bool vr_json_object_array_size(const vr_json_document *document, const char *key,
                               size_t *size) {
    if (document == NULL || key == NULL || size == NULL) return false;
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *item;
        if (!yyjson_mut_is_obj(root)) return false;
        item = yyjson_mut_obj_get(root, key);
        if (!yyjson_mut_is_arr(item)) return false;
        *size = yyjson_mut_arr_size(item);
        return true;
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        const yyjson_val *item;
        if (!yyjson_is_obj(root)) return false;
        item = yyjson_obj_get(root, key);
        if (!yyjson_is_arr(item)) return false;
        *size = yyjson_arr_size(item);
        return true;
    }
}

bool vr_json_object_array_string(const vr_json_document *document, const char *key,
                                 size_t index, const char **value,
                                 size_t *value_length) {
    if (document == NULL || key == NULL || value == NULL || value_length == NULL) {
        return false;
    }
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *array;
        const yyjson_mut_val *item;
        if (!yyjson_mut_is_obj(root)) return false;
        array = yyjson_mut_obj_get(root, key);
        if (!yyjson_mut_is_arr(array)) return false;
        item = yyjson_mut_arr_get(array, index);
        if (!yyjson_mut_is_str(item)) return false;
        *value = yyjson_mut_get_str(item);
        *value_length = yyjson_mut_get_len(item);
        return *value != NULL;
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        const yyjson_val *array;
        const yyjson_val *item;
        if (!yyjson_is_obj(root)) return false;
        array = yyjson_obj_get(root, key);
        if (!yyjson_is_arr(array)) return false;
        item = yyjson_arr_get(array, index);
        if (!yyjson_is_str(item)) return false;
        *value = yyjson_get_str(item);
        *value_length = yyjson_get_len(item);
        return *value != NULL;
    }
}

bool vr_json_object_string(const vr_json_document *document, const char *key,
                           const char **value, size_t *value_length) {
    const yyjson_val *root;
    const yyjson_val *item;
    if (document == NULL || key == NULL || value == NULL || value_length == NULL) {
        return false;
    }
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *mutable = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *mutable_item;
        if (!yyjson_mut_is_obj(mutable)) {
            return false;
        }
        mutable_item = yyjson_mut_obj_get(mutable, key);
        if (!yyjson_mut_is_str(mutable_item)) {
            return false;
        }
        *value = yyjson_mut_get_str(mutable_item);
        *value_length = yyjson_mut_get_len(mutable_item);
        return *value != NULL;
    }
    root = yyjson_doc_get_root(document->document);
    if (!yyjson_is_obj(root)) return false;
    item = yyjson_obj_get(root, key);
    if (!yyjson_is_str(item)) return false;
    *value = yyjson_get_str(item);
    *value_length = yyjson_get_len(item);
    return *value != NULL;
}

bool vr_json_object_bool(const vr_json_document *document, const char *key, bool *value) {
    const yyjson_val *root;
    const yyjson_val *item;
    if (document == NULL || key == NULL || value == NULL) {
        return false;
    }
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *mutable = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *mutable_item;
        if (!yyjson_mut_is_obj(mutable)) return false;
        mutable_item = yyjson_mut_obj_get(mutable, key);
        if (!yyjson_mut_is_bool(mutable_item)) return false;
        *value = yyjson_mut_get_bool(mutable_item);
        return true;
    }
    root = yyjson_doc_get_root(document->document);
    if (!yyjson_is_obj(root)) return false;
    item = yyjson_obj_get(root, key);
    if (!yyjson_is_bool(item)) return false;
    *value = yyjson_get_bool(item);
    return true;
}

bool vr_json_array_size(const vr_json_document *document, size_t *size) {
    if (document == NULL || size == NULL) return false;
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        if (!yyjson_mut_is_arr(root)) return false;
        *size = yyjson_mut_arr_size(root);
        return true;
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        if (!yyjson_is_arr(root)) return false;
        *size = yyjson_arr_size(root);
    }
    return true;
}

static const yyjson_val *immutable_value(const vr_json_document *document,
                                         vr_json_value value) {
    if (document == NULL || document->document == NULL || value == NULL ||
        document->mutable_document != NULL) return NULL;
    return (const yyjson_val *)value;
}

vr_json_value vr_json_root_value(const vr_json_document *document) {
    if (document == NULL || document->document == NULL ||
        document->mutable_document != NULL) return NULL;
    return yyjson_doc_get_root(document->document);
}

bool vr_json_value_is_object(const vr_json_document *document, vr_json_value value) {
    return yyjson_is_obj(immutable_value(document, value));
}

bool vr_json_value_is_array(const vr_json_document *document, vr_json_value value) {
    return yyjson_is_arr(immutable_value(document, value));
}

bool vr_json_value_is_string(const vr_json_document *document, vr_json_value value,
                             const char **text, size_t *text_length) {
    const yyjson_val *node = immutable_value(document, value);
    if (text == NULL || text_length == NULL || !yyjson_is_str(node)) return false;
    *text = yyjson_get_str(node);
    *text_length = yyjson_get_len(node);
    return *text != NULL;
}

bool vr_json_value_is_bool(const vr_json_document *document, vr_json_value value,
                           bool *result) {
    const yyjson_val *node = immutable_value(document, value);
    if (result == NULL || !yyjson_is_bool(node)) return false;
    *result = yyjson_get_bool(node);
    return true;
}

bool vr_json_value_is_null(const vr_json_document *document, vr_json_value value) {
    const yyjson_val *node = immutable_value(document, value);
    return node != NULL && yyjson_is_null(node);
}

bool vr_json_value_write(const vr_json_document *document, vr_json_value value,
                         size_t max_bytes, char **output, size_t *output_length,
                         vr_error *error) {
    const yyjson_val *node = immutable_value(document, value);
    size_t length = 0U;
    char *serialized;
    if (node == NULL || max_bytes == 0U || output == NULL || output_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid JSON value serialization arguments");
        return false;
    }
    *output = NULL;
    *output_length = 0U;
    serialized = yyjson_val_write(node, 0U, &length);
    if (serialized == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to serialize JSON value");
        return false;
    }
    if (length > max_bytes) {
        free(serialized);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "JSON value exceeds the configured byte limit");
        return false;
    }
    *output = serialized;
    *output_length = length;
    vr_error_clear(error);
    return true;
}

bool vr_json_value_i64(const vr_json_document *document, vr_json_value value,
                       int64_t *result) {
    const yyjson_val *node = immutable_value(document, value);
    if (result == NULL) return false;
    if (yyjson_is_sint(node)) {
        *result = yyjson_get_sint(node);
        return true;
    }
    if (yyjson_is_uint(node) && yyjson_get_uint(node) <= (uint64_t)INT64_MAX) {
        *result = (int64_t)yyjson_get_uint(node);
        return true;
    }
    return false;
}

bool vr_json_value_number(const vr_json_document *document, vr_json_value value,
                          double *result) {
    const yyjson_val *node = immutable_value(document, value);
    if (result == NULL || !yyjson_is_num(node)) return false;
    *result = yyjson_get_num(node);
    return true;
}

bool vr_json_values_equal(const vr_json_document *document, vr_json_value left,
                          vr_json_value right) {
    return yyjson_equals(immutable_value(document, left), immutable_value(document, right));
}

bool vr_json_value_u64(const vr_json_document *document, vr_json_value value,
                       uint64_t *result) {
    const yyjson_val *node = immutable_value(document, value);
    if (result == NULL) return false;
    if (yyjson_is_uint(node)) {
        *result = yyjson_get_uint(node);
        return true;
    }
    if (yyjson_is_sint(node) && yyjson_get_sint(node) >= 0) {
        *result = (uint64_t)yyjson_get_sint(node);
        return true;
    }
    return false;
}

size_t vr_json_value_size(const vr_json_document *document, vr_json_value value) {
    const yyjson_val *node = immutable_value(document, value);
    if (yyjson_is_obj(node)) return yyjson_obj_size(node);
    if (yyjson_is_arr(node)) return yyjson_arr_size(node);
    return 0U;
}

vr_json_value vr_json_object_get_value(const vr_json_document *document,
                                       vr_json_value object, const char *key) {
    const yyjson_val *node = immutable_value(document, object);
    if (key == NULL || !yyjson_is_obj(node)) return NULL;
    return yyjson_obj_get(node, key);
}

vr_json_value vr_json_object_get_last_value(const vr_json_document *document,
                                            vr_json_value object, const char *key) {
    const yyjson_val *node = immutable_value(document, object);
    yyjson_obj_iter iterator;
    if (key == NULL || !yyjson_obj_iter_init(node, &iterator)) return NULL;
    size_t length = strlen(key);
    yyjson_val *item_key;
    vr_json_value last = NULL;
    while ((item_key = yyjson_obj_iter_next(&iterator)) != NULL) {
        if (yyjson_get_len(item_key) == length &&
            memcmp(yyjson_get_str(item_key), key, length) == 0) {
            last = yyjson_obj_iter_get_val(item_key);
        }
    }
    return last;
}

vr_json_value vr_json_array_get_value(const vr_json_document *document,
                                      vr_json_value array, size_t index) {
    const yyjson_val *node = immutable_value(document, array);
    if (!yyjson_is_arr(node) || index >= yyjson_arr_size(node)) return NULL;
    return yyjson_arr_get(node, index);
}

bool vr_json_array_visit(const vr_json_document *document, vr_json_value array,
                          vr_json_array_visitor visitor, void *context) {
    const yyjson_val *node = immutable_value(document, array);
    yyjson_arr_iter iterator;
    if (visitor == NULL || !yyjson_arr_iter_init(node, &iterator)) return false;
    size_t index = 0U;
    yyjson_val *value;
    while ((value = yyjson_arr_iter_next(&iterator)) != NULL) {
        if (!visitor(document, value, index++, context)) return false;
    }
    return true;
}

bool vr_json_object_entry_at(const vr_json_document *document, vr_json_value object,
                             size_t index, const char **key, size_t *key_length,
                             vr_json_value *value) {
    const yyjson_val *node = immutable_value(document, object);
    yyjson_obj_iter iterator;
    yyjson_val *item_key;
    size_t current;
    if (key == NULL || key_length == NULL || value == NULL || !yyjson_is_obj(node) ||
        index >= yyjson_obj_size(node) || !yyjson_obj_iter_init(node, &iterator)) return false;
    item_key = NULL;
    for (current = 0U; current <= index; ++current) {
        item_key = yyjson_obj_iter_next(&iterator);
        if (item_key == NULL) return false;
    }
    *key = yyjson_get_str(item_key);
    *key_length = yyjson_get_len(item_key);
    *value = yyjson_obj_iter_get_val(item_key);
    return *key != NULL && *value != NULL;
}

bool vr_json_array_object_string(const vr_json_document *document, size_t index,
                                 const char *key, const char **value,
                                 size_t *value_length) {
    if (document == NULL || key == NULL || value == NULL || value_length == NULL) return false;
    if (document->mutable_document != NULL) {
        const yyjson_mut_val *root = yyjson_mut_doc_get_root(document->mutable_document);
        const yyjson_mut_val *object;
        const yyjson_mut_val *item;
        if (!yyjson_mut_is_arr(root)) return false;
        object = yyjson_mut_arr_get(root, index);
        if (!yyjson_mut_is_obj(object)) return false;
        item = yyjson_mut_obj_get(object, key);
        if (!yyjson_mut_is_str(item)) return false;
        *value = yyjson_mut_get_str(item);
        *value_length = yyjson_mut_get_len(item);
        return *value != NULL;
    }
    {
        const yyjson_val *root = yyjson_doc_get_root(document->document);
        const yyjson_val *object;
        const yyjson_val *item;
        if (!yyjson_is_arr(root)) return false;
        object = yyjson_arr_get(root, index);
        if (!yyjson_is_obj(object)) return false;
        item = yyjson_obj_get(object, key);
        if (!yyjson_is_str(item)) return false;
        *value = yyjson_get_str(item);
        *value_length = yyjson_get_len(item);
        return *value != NULL;
    }
}

bool vr_json_array_object_set_string(vr_json_document *document, size_t index,
                                     const char *key, const char *value,
                                     size_t value_length, vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *object;
    yyjson_mut_val *key_value;
    yyjson_mut_val *string_value;
    if (key == NULL || value == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_arr(root) || index >= yyjson_mut_arr_size(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON array object field");
        return false;
    }
    object = yyjson_mut_arr_get(root, index);
    if (!yyjson_mut_is_obj(object)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON array item is not an object");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    string_value = yyjson_mut_strncpy(document->mutable_document, value, value_length);
    if (key_value == NULL || string_value == NULL ||
        !yyjson_mut_obj_put(object, key_value, string_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON array object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

static yyjson_mut_val *object_array_item(vr_json_document *document,
                                         const char *array_key, size_t index,
                                         vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *array;
    if (array_key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object array");
        return NULL;
    }
    array = yyjson_mut_obj_get(root, array_key);
    if (!yyjson_mut_is_arr(array) || index >= yyjson_mut_arr_size(array) ||
        !yyjson_mut_is_obj(yyjson_mut_arr_get(array, index))) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON array object field");
        return NULL;
    }
    return yyjson_mut_arr_get(array, index);
}

bool vr_json_object_array_object_set_string(vr_json_document *document,
                                           const char *array_key, size_t index,
                                           const char *key, const char *value,
                                           size_t value_length, vr_error *error) {
    yyjson_mut_val *object;
    yyjson_mut_val *key_value;
    yyjson_mut_val *string_value;
    if (key == NULL || value == NULL ||
        (object = object_array_item(document, array_key, index, error)) == NULL)
        return false;
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    string_value = yyjson_mut_strncpy(document->mutable_document, value, value_length);
    if (key_value == NULL || string_value == NULL ||
        !yyjson_mut_obj_put(object, key_value, string_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON array object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_array_object_set_i64(vr_json_document *document,
                                         const char *array_key, size_t index,
                                         const char *key, int64_t value,
                                         vr_error *error) {
    yyjson_mut_val *object;
    yyjson_mut_val *key_value;
    yyjson_mut_val *integer_value;
    if (key == NULL ||
        (object = object_array_item(document, array_key, index, error)) == NULL)
        return false;
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    integer_value = yyjson_mut_sint(document->mutable_document, value);
    if (key_value == NULL || integer_value == NULL ||
        !yyjson_mut_obj_put(object, key_value, integer_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON array object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

/* serde_json::Value keeps the last duplicate key. Sort references rather
 * than repeatedly scanning a large object's growing mutable key list.
 * Handle embedded NUL using exact decoded key lengths. The only caller
 * applies its whole-frame 127-container admission before JSON parsing. */
typedef struct {const yyjson_val *key;size_t order;} vr_json_copy_entry;
static int vr_json_copy_key_cmp(const yyjson_val *a,const yyjson_val *b) {
    size_t an=yyjson_get_len(a),bn=yyjson_get_len(b),n=an<bn?an:bn;
    int cmp=memcmp(yyjson_get_str(a),yyjson_get_str(b),n);
    return cmp?cmp:an<bn?-1:an>bn?1:0;
}
static int vr_json_copy_entry_cmp(const void *a,const void *b) {
    const vr_json_copy_entry *x=a,*y=b;
    int cmp=vr_json_copy_key_cmp(x->key,y->key);
    return cmp?cmp:x->order<y->order?-1:x->order>y->order?1:0;
}
static yyjson_mut_val *vr_json_copy_last(yyjson_mut_doc *dst,const yyjson_val *node,unsigned depth) {
    if (!node) return yyjson_mut_null(dst);
    if (!yyjson_is_arr(node) && !yyjson_is_obj(node)) return yyjson_val_mut_copy(dst,node);
    if(depth>=127U) return NULL;
    if (yyjson_is_arr(node)) {
        yyjson_mut_val *out=yyjson_mut_arr(dst);
        if (!out) return NULL;
        yyjson_arr_iter it;
        if(!yyjson_arr_iter_init(node,&it)) return NULL;
        yyjson_val *item;
        while((item=yyjson_arr_iter_next(&it))!=NULL) {
            yyjson_mut_val *value=vr_json_copy_last(dst,item,depth+1U);
            if(!value || !yyjson_mut_arr_append(out,value)) return NULL;
        }
        return out;
    }
    yyjson_mut_val *out=yyjson_mut_obj(dst);
    if(!out) return NULL;
    size_t count=yyjson_obj_size(node);
    if(!count) return out;
    if(count>SIZE_MAX/sizeof(vr_json_copy_entry)) return NULL;
    vr_json_copy_entry *entries=malloc(count*sizeof(*entries));
    if(!entries) return NULL;
    yyjson_obj_iter it;
    if(!yyjson_obj_iter_init(node,&it)) {free(entries);return NULL;}
    yyjson_val *key;
    size_t i=0;
    while((key=yyjson_obj_iter_next(&it))!=NULL) {
        entries[i]=(vr_json_copy_entry){.key=key,.order=i};++i;
    }
    qsort(entries,count,sizeof(*entries),vr_json_copy_entry_cmp);
    for(i=0;i<count;i++) {
        if(i+1U<count && vr_json_copy_key_cmp(entries[i].key,entries[i+1U].key)==0) continue;
        key=(yyjson_val *)entries[i].key;
        yyjson_mut_val *name=yyjson_mut_strncpy(dst,yyjson_get_str(key),yyjson_get_len(key));
        yyjson_mut_val *value=vr_json_copy_last(dst,yyjson_obj_iter_get_val(key),depth+1U);
        if(!name || !value || !yyjson_mut_obj_add(out,name,value)) {free(entries);return NULL;}
    }
    free(entries);return out;
}
bool vr_json_clone_object_last(const vr_json_document *source,vr_json_value object,
                                vr_json_document **output,vr_error *error) {
    if(!output){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid JSON clone output");
        return false;
    }
    *output=NULL;
    const yyjson_val *node=immutable_value(source,object);
    if(!yyjson_is_obj(node)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid JSON object to clone");
        return false;
    }
    vr_json_document *copy=calloc(1,sizeof(*copy));
    if(copy)copy->mutable_document=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=copy&&copy->mutable_document?vr_json_copy_last(copy->mutable_document,node,0U):NULL;
    if(!root){
        vr_json_document_free(copy);
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to clone bounded JSON object");
        return false;
    }
    yyjson_mut_doc_set_root(copy->mutable_document,root);
    *output=copy;vr_error_clear(error);return true;
}
bool vr_json_object_array_object_copy_value(vr_json_document *document,
                                           const char *array_key,size_t index,const char *key,
                                           const vr_json_document *source,vr_json_value value,vr_error *error) {
    const yyjson_val *node=immutable_value(source,value);
    yyjson_mut_val *object=key?object_array_item(document,array_key,index,error):NULL;
    if (!object || (value && !node)) return false;
    yyjson_mut_val *name=yyjson_mut_strcpy(document->mutable_document,key);
    yyjson_mut_val *copy=vr_json_copy_last(document->mutable_document,node,0U);
    if (!name || !copy || !yyjson_mut_obj_put(object,name,copy)) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to copy JSON array object field");
        return false;
    }
    vr_error_clear(error);return true;
}

bool vr_json_array_object_remove(vr_json_document *document, size_t index,
                                 const char *key, vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *object;
    if (key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_arr(root) || index >= yyjson_mut_arr_size(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON array object field");
        return false;
    }
    object = yyjson_mut_arr_get(root, index);
    if (!yyjson_mut_is_obj(object)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON array item is not an object");
        return false;
    }
    (void)yyjson_mut_obj_remove_str(object, key);
    vr_error_clear(error);
    return true;
}

bool vr_json_object_set_string(vr_json_document *document, const char *key,
                               const char *value, size_t value_length,
                               vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *key_value;
    yyjson_mut_val *string_value;
    if (key == NULL || value == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    string_value = yyjson_mut_strncpy(document->mutable_document, value, value_length);
    if (key_value == NULL || string_value == NULL ||
        !yyjson_mut_obj_put(root, key_value, string_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_set_bool(vr_json_document *document, const char *key,
                             bool value, vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *key_value;
    yyjson_mut_val *boolean_value;
    if (key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    boolean_value = yyjson_mut_bool(document->mutable_document, value);
    if (key_value == NULL || boolean_value == NULL ||
        !yyjson_mut_obj_put(root, key_value, boolean_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_set_i64(vr_json_document *document, const char *key,
                            int64_t value, vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *key_value;
    yyjson_mut_val *integer_value;
    if (key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    integer_value = yyjson_mut_sint(document->mutable_document, value);
    if (key_value == NULL || integer_value == NULL ||
        !yyjson_mut_obj_put(root, key_value, integer_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_set_u64(vr_json_document *document, const char *key,
                            uint64_t value, vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *key_value;
    yyjson_mut_val *integer_value;
    if (key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    integer_value = yyjson_mut_uint(document->mutable_document, value);
    if (key_value == NULL || integer_value == NULL ||
        !yyjson_mut_obj_put(root, key_value, integer_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_set_null(vr_json_document *document, const char *key,
                             vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *key_value;
    yyjson_mut_val *null_value;
    if (key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    null_value = yyjson_mut_null(document->mutable_document);
    if (key_value == NULL || null_value == NULL ||
        !yyjson_mut_obj_put(root, key_value, null_value)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_copy_value(vr_json_document *document, const char *key,
                               const vr_json_document *source, vr_json_value value,
                               vr_error *error) {
    const yyjson_val *node = immutable_value(source, value);
    yyjson_mut_val *root = mutable_root(document, error);
    if (key == NULL || node == NULL || !yyjson_mut_is_obj(root)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON field to copy");
        return false;
    }
    yyjson_mut_val *name = yyjson_mut_strcpy(document->mutable_document, key);
    yyjson_mut_val *copy = yyjson_val_mut_copy(document->mutable_document, node);
    if (name == NULL || copy == NULL || !yyjson_mut_obj_put(root, name, copy)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to copy JSON field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_copy_value_last(vr_json_document *document,const char *key,
    const vr_json_document *source,vr_json_value value,vr_error *error) {
    const yyjson_val *node=immutable_value(source,value);
    yyjson_mut_val *root=mutable_root(document,error);
    if(!source||!key||(value&&!node)||!yyjson_mut_is_obj(root)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid bounded JSON Value to copy");return false;
    }
    yyjson_mut_val *name=yyjson_mut_strcpy(document->mutable_document,key);
    yyjson_mut_val *copy=vr_json_copy_last(document->mutable_document,node,0U);
    if(!name||!copy||!yyjson_mut_obj_put(root,name,copy)) {
        vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"unable to copy bounded JSON Value");return false;
    }
    vr_error_clear(error);return true;
}

bool vr_json_object_set_string_array(vr_json_document *document, const char *key,
                                     const char *const values[],
                                     const size_t value_lengths[], size_t count,
                                     vr_error *error) {
    yyjson_mut_val *root;
    yyjson_mut_val *key_value;
    yyjson_mut_val *array;
    size_t index;
    if (key == NULL || (count != 0U && (values == NULL || value_lengths == NULL)) ||
        (root = mutable_root(document, error)) == NULL || !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    key_value = yyjson_mut_strcpy(document->mutable_document, key);
    array = yyjson_mut_arr(document->mutable_document);
    if (key_value == NULL || array == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    for (index = 0U; index < count; ++index) {
        yyjson_mut_val *item;
        if (values[index] == NULL) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON array string is missing");
            return false;
        }
        item = yyjson_mut_strncpy(document->mutable_document, values[index],
                                  value_lengths[index]);
        if (item == NULL || !yyjson_mut_arr_append(array, item)) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to build JSON string array");
            return false;
        }
    }
    if (!yyjson_mut_obj_put(root, key_value, array)) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to update JSON object field");
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_json_object_remove(vr_json_document *document, const char *key,
                           vr_error *error) {
    yyjson_mut_val *root;
    if (key == NULL || (root = mutable_root(document, error)) == NULL ||
        !yyjson_mut_is_obj(root)) {
        if (error != NULL && error->code == VR_ERROR_NONE)
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object field");
        return false;
    }
    (void)yyjson_mut_obj_remove_str(root, key);
    vr_error_clear(error);
    return true;
}

bool vr_json_write(const vr_json_document *document, char **output,
                   size_t *output_length, vr_error *error) {
    size_t length = 0U;
    char *serialized;
    if (document == NULL || output == NULL || output_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON serialization arguments");
        return false;
    }
    *output = NULL;
    *output_length = 0U;
    serialized = document->mutable_document != NULL
        ? yyjson_mut_write(document->mutable_document, 0U, &length)
        : yyjson_write(document->document, 0U, &length);
    if (serialized == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize JSON document");
        return false;
    }
    *output = serialized;
    *output_length = length;
    vr_error_clear(error);
    return true;
}

bool vr_json_write_pretty(const vr_json_document *document, char **output,
                          size_t *output_length, vr_error *error) {
    size_t length = 0U;
    char *serialized;
    if (document == NULL || output == NULL || output_length == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON serialization arguments");
        return false;
    }
    *output = NULL;
    *output_length = 0U;
    serialized = document->mutable_document != NULL
        ? yyjson_mut_write(document->mutable_document, YYJSON_WRITE_PRETTY_TWO_SPACES, &length)
        : yyjson_write(document->document, YYJSON_WRITE_PRETTY_TWO_SPACES, &length);
    if (serialized == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to serialize pretty JSON document");
        return false;
    }
    *output = serialized;
    *output_length = length;
    vr_error_clear(error);
    return true;
}

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    size_t limit;
    bool serde_numbers;
} vr_canonical_buffer;

typedef struct {
    const char *key;
    size_t key_length;
    const yyjson_val *value;
    size_t order;
} vr_canonical_entry;

static bool canonical_reserve(vr_canonical_buffer *buffer, size_t more,
                              vr_error *error) {
    size_t needed;
    size_t capacity;
    char *resized;
    if (more > buffer->limit || buffer->length > buffer->limit - more) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "canonical JSON exceeds the configured byte limit");
        return false;
    }
    needed = buffer->length + more + 1U;
    if (needed <= buffer->capacity) return true;
    capacity = buffer->capacity == 0U ? 128U : buffer->capacity;
    while (capacity < needed) {
        if (capacity > (SIZE_MAX / 2U)) {
            capacity = needed;
            break;
        }
        capacity *= 2U;
    }
    resized = realloc(buffer->data, capacity);
    if (resized == NULL) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                     "unable to allocate canonical JSON output");
        return false;
    }
    buffer->data = resized;
    buffer->capacity = capacity;
    return true;
}

static bool canonical_append(vr_canonical_buffer *buffer, const char *data,
                             size_t length, vr_error *error) {
    if (!canonical_reserve(buffer, length, error)) return false;
    if (length != 0U) memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static bool canonical_append_byte(vr_canonical_buffer *buffer, char byte,
                                  vr_error *error) {
    return canonical_append(buffer, &byte, 1U, error);
}

static bool canonical_append_string(vr_canonical_buffer *buffer,
                                    const char *text, size_t length,
                                    vr_error *error) {
    static const char hex[] = "0123456789abcdef";
    size_t index;
    if (!canonical_append_byte(buffer, '"', error)) return false;
    for (index = 0U; index < length; ++index) {
        const unsigned char byte = (unsigned char)text[index];
        const char *escape = NULL;
        switch (byte) {
            case '"': escape = "\\\""; break;
            case '\\': escape = "\\\\"; break;
            case '\b': escape = "\\b"; break;
            case '\f': escape = "\\f"; break;
            case '\n': escape = "\\n"; break;
            case '\r': escape = "\\r"; break;
            case '\t': escape = "\\t"; break;
            default: break;
        }
        if (escape != NULL) {
            if (!canonical_append(buffer, escape, 2U, error)) return false;
        } else if (byte < 0x20U) {
            char encoded[6] = {'\\', 'u', '0', '0', hex[byte >> 4U], hex[byte & 0x0fU]};
            if (!canonical_append(buffer, encoded, sizeof(encoded), error)) return false;
        } else if (!canonical_append(buffer, (const char *)&text[index], 1U, error)) {
            return false;
        }
    }
    return canonical_append_byte(buffer, '"', error);
}

static int canonical_entry_compare(const void *left, const void *right) {
    const vr_canonical_entry *a = left;
    const vr_canonical_entry *b = right;
    const size_t common = a->key_length < b->key_length ? a->key_length : b->key_length;
    const int compared = memcmp(a->key, b->key, common);
    if (compared != 0) return compared;
    if (a->key_length != b->key_length) return a->key_length < b->key_length ? -1 : 1;
    return a->order < b->order ? -1 : a->order > b->order ? 1 : 0;
}

static bool canonical_value(vr_canonical_buffer *buffer, const yyjson_val *value,
                            unsigned int depth, vr_error *error) {
    if (depth > 256U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "JSON nesting is too deep");
        return false;
    }
    if (yyjson_is_obj(value)) {
        const size_t count = yyjson_obj_size(value);
        vr_canonical_entry *entries = count == 0U ? NULL : calloc(count, sizeof(*entries));
        yyjson_obj_iter iterator;
        yyjson_val *key_value;
        size_t index = 0U;
        bool first = true;
        bool okay = true;
        if (count != 0U && entries == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to sort JSON object keys");
            return false;
        }
        if (!yyjson_obj_iter_init(value, &iterator)) {
            free(entries);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object");
            return false;
        }
        while ((key_value = yyjson_obj_iter_next(&iterator)) != NULL && index < count) {
            entries[index].key = yyjson_get_str(key_value);
            entries[index].key_length = yyjson_get_len(key_value);
            entries[index].value = yyjson_obj_iter_get_val(key_value);
            entries[index].order = index;
            if (entries[index].key == NULL || entries[index].value == NULL) {
                okay = false;
                break;
            }
            ++index;
        }
        if (!okay || index != count) {
            free(entries);
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON object entry");
            return false;
        }
        if (count > 1U) qsort(entries, count, sizeof(*entries), canonical_entry_compare);
        okay = canonical_append_byte(buffer, '{', error);
        index = 0U;
        while (okay && index < count) {
            size_t last = index;
            while (last + 1U < count &&
                   entries[last].key_length == entries[last + 1U].key_length &&
                   memcmp(entries[last].key, entries[last + 1U].key,
                          entries[last].key_length) == 0) ++last;
            if (!first && !canonical_append_byte(buffer, ',', error)) okay = false;
            if (okay) okay = canonical_append_string(buffer, entries[last].key,
                                                       entries[last].key_length, error);
            if (okay) okay = canonical_append_byte(buffer, ':', error);
            if (okay) okay = canonical_value(buffer, entries[last].value,
                                               depth + 1U, error);
            first = false;
            index = last + 1U;
        }
        if (okay) okay = canonical_append_byte(buffer, '}', error);
        free(entries);
        return okay;
    }
    if (yyjson_is_arr(value)) {
        yyjson_arr_iter iterator;
        yyjson_val *item;
        bool first = true;
        if (!yyjson_arr_iter_init(value, &iterator) ||
            !canonical_append_byte(buffer, '[', error)) return false;
        while ((item = yyjson_arr_iter_next(&iterator)) != NULL) {
            if (!first && !canonical_append_byte(buffer, ',', error)) return false;
            if (!canonical_value(buffer, item, depth + 1U, error)) return false;
            first = false;
        }
        return canonical_append_byte(buffer, ']', error);
    }
    if (buffer->serde_numbers && yyjson_is_num(value)) {
        char number[64];
        size_t n = vr_serde_write_number(value, number);
        if (!n) {
            vr_error_set(error, VR_ERROR_INTERNAL, "unable to serialize JSON number");
            return false;
        }
        return canonical_append(buffer, number, n, error);
    }
    {
        size_t length = 0U;
        char *serialized = yyjson_val_write(value, 0U, &length);
        bool okay;
        if (serialized == NULL) {
            vr_error_set(error, VR_ERROR_OUT_OF_MEMORY,
                         "unable to serialize canonical JSON value");
            return false;
        }
        okay = canonical_append(buffer, serialized, length, error);
        free(serialized);
        return okay;
    }
}

static bool write_canonical(const vr_json_document *document, size_t max_bytes,
                            char **output, size_t *output_length, bool serde_numbers,
                            vr_error *error) {
    vr_canonical_buffer buffer = {.serde_numbers = serde_numbers};
    const yyjson_val *root;
    if (document == NULL || output == NULL || output_length == NULL || max_bytes == 0U ||
        document->mutable_document != NULL || document->document == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid canonical JSON serialization arguments");
        return false;
    }
    *output = NULL;
    *output_length = 0U;
    buffer.limit = max_bytes;
    root = yyjson_doc_get_root(document->document);
    if (!canonical_value(&buffer, root, 0U, error)) {
        free(buffer.data);
        return false;
    }
    *output = buffer.data;
    *output_length = buffer.length;
    vr_error_clear(error);
    return true;
}

bool vr_json_write_canonical(const vr_json_document *document, size_t max_bytes,
                             char **output, size_t *output_length, vr_error *error) {
    return write_canonical(document, max_bytes, output, output_length, false, error);
}

/* Validate superseded keys as well. serde_json parses each member before
 * inserting it into the last-value-wins map. */
static bool serde_numbers(yyjson_val *value, unsigned depth) {
    if (depth > 127U) return false;
    if (yyjson_is_raw(value)) return vr_serde_parse_number(value);
    size_t i, count;
    yyjson_val *key, *item;
    yyjson_arr_foreach(value, i, count, item) {
        if (!serde_numbers(item, depth + 1U)) return false;
    }
    yyjson_obj_foreach(value, i, count, key, item) {
        if (!serde_numbers(item, depth + 1U)) return false;
    }
    return true;
}

bool vr_json_canonicalize_serde(const char *input, size_t length, size_t limit,
                                char **output, size_t *output_length, vr_error *error) {
    if (output) *output = NULL;
    if (output_length) *output_length = 0U;
    if (!input || !length || length > limit || !output || !output_length) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid canonical JSON input");
        return false;
    }
    vr_json_document doc = {.document = yyjson_read(input, length, YYJSON_READ_NUMBER_AS_RAW)};
    if (!doc.document || !serde_numbers(yyjson_doc_get_root(doc.document), 0U)) {
        yyjson_doc_free(doc.document);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid JSON or number out of range");
        return false;
    }
    bool ok = write_canonical(&doc, limit, output, output_length, true, error);
    yyjson_doc_free(doc.document);
    return ok;
}
