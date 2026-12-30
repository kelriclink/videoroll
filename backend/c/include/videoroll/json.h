#ifndef VIDEOROLL_JSON_H
#define VIDEOROLL_JSON_H

#include "videoroll/error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vr_json_document vr_json_document;
/* Opaque read-only node reference, valid while its document remains alive. */
typedef const void *vr_json_value;

/* The parsed document owns all returned string views. */
bool vr_json_parse(const char *input, size_t input_length, size_t max_bytes,
                   vr_json_document **document, vr_error *error);
void vr_json_document_free(vr_json_document *document);
bool vr_json_root_is_object(const vr_json_document *document);
bool vr_json_object_has(const vr_json_document *document, const char *key);
bool vr_json_object_is_null(const vr_json_document *document, const char *key);
/* Count exact keys in an immutable object, including repeated decoded keys. */
size_t vr_json_object_key_count(const vr_json_document *document, const char *key);
bool vr_json_object_has_only_field(const vr_json_document *document,
                                   const char *allowed_key);
bool vr_json_object_has_only_keys(const vr_json_document *document,
                                  const char *const allowed_keys[],
                                  size_t allowed_key_count);
bool vr_json_object_i64(const vr_json_document *document, const char *key,
                        int64_t *value);
bool vr_json_object_u64(const vr_json_document *document, const char *key,
                        uint64_t *value);
bool vr_json_object_array_size(const vr_json_document *document, const char *key,
                               size_t *size);
bool vr_json_object_array_string(const vr_json_document *document, const char *key,
                                 size_t index, const char **value,
                                 size_t *value_length);
bool vr_json_object_string(const vr_json_document *document, const char *key,
                           const char **value, size_t *value_length);
bool vr_json_object_bool(const vr_json_document *document, const char *key, bool *value);
bool vr_json_array_size(const vr_json_document *document, size_t *size);
bool vr_json_array_object_string(const vr_json_document *document, size_t index,
                                 const char *key, const char **value,
                                 size_t *value_length);
vr_json_value vr_json_root_value(const vr_json_document *document);
bool vr_json_value_is_object(const vr_json_document *document, vr_json_value value);
bool vr_json_value_is_array(const vr_json_document *document, vr_json_value value);
bool vr_json_value_is_string(const vr_json_document *document, vr_json_value value,
                             const char **text, size_t *text_length);
bool vr_json_value_is_bool(const vr_json_document *document, vr_json_value value,
                           bool *result);
bool vr_json_value_is_null(const vr_json_document *document, vr_json_value value);
bool vr_json_value_write(const vr_json_document *document, vr_json_value value,
                         size_t max_bytes, char **output, size_t *output_length,
                         vr_error *error);
bool vr_json_value_i64(const vr_json_document *document, vr_json_value value,
                       int64_t *result);
bool vr_json_value_number(const vr_json_document *document, vr_json_value value,
                          double *result);
bool vr_json_value_u64(const vr_json_document *document, vr_json_value value,
                       uint64_t *result);
size_t vr_json_value_size(const vr_json_document *document, vr_json_value value);
vr_json_value vr_json_object_get_value(const vr_json_document *document,
                                       vr_json_value object, const char *key);
/* For fields originally decoded through serde_json::Value (last duplicate
 * wins), use length-aware sequential lookup. */
vr_json_value vr_json_object_get_last_value(const vr_json_document *document,
                                            vr_json_value object, const char *key);
vr_json_value vr_json_array_get_value(const vr_json_document *document,
                                      vr_json_value array, size_t index);
/* Immutable sequential walk; callback false aborts immediately. O(n) even
 * for non-flat arrays. Callback must not mutate/free the document. */
typedef bool (*vr_json_array_visitor)(const vr_json_document *document,
                                     vr_json_value value, size_t index, void *context);
bool vr_json_array_visit(const vr_json_document *document, vr_json_value array,
                          vr_json_array_visitor visitor, void *context);
bool vr_json_object_entry_at(const vr_json_document *document, vr_json_value object,
                             size_t index, const char **key, size_t *key_length,
                             vr_json_value *value);
bool vr_json_array_object_set_string(vr_json_document *document, size_t index,
                                     const char *key, const char *value,
                                     size_t value_length, vr_error *error);
bool vr_json_object_array_object_set_string(vr_json_document *document,
                                           const char *array_key, size_t index,
                                           const char *key, const char *value,
                                           size_t value_length, vr_error *error);
bool vr_json_object_array_object_set_i64(vr_json_document *document,
                                         const char *array_key, size_t index,
                                         const char *key, int64_t value,
                                         vr_error *error);
/* Copy an immutable source Value, last duplicate keys win recursively,
 * maximum 127 container depth; missing source is JSON null. */
/* Clone an immutable object into an independently owned mutable document,
 * recursively resolving duplicate keys last-wins, depth <=127. Only write/
 * root mutation APIs apply to the returned copy. */
bool vr_json_clone_object_last(const vr_json_document *source,vr_json_value object,
                                vr_json_document **output,vr_error *error);
bool vr_json_object_array_object_copy_value(vr_json_document *document,
                                           const char *array_key,size_t index,const char *key,
                                           const vr_json_document *source,vr_json_value value,vr_error *error);
bool vr_json_array_object_remove(vr_json_document *document, size_t index,
                                 const char *key, vr_error *error);
bool vr_json_object_set_string(vr_json_document *document, const char *key,
                               const char *value, size_t value_length,
                               vr_error *error);
bool vr_json_object_set_bool(vr_json_document *document, const char *key,
                             bool value, vr_error *error);
bool vr_json_object_set_i64(vr_json_document *document, const char *key,
                            int64_t value, vr_error *error);
bool vr_json_object_set_u64(vr_json_document *document, const char *key,
                            uint64_t value, vr_error *error);
bool vr_json_object_set_null(vr_json_document *document, const char *key,
                             vr_error *error);
bool vr_json_object_copy_value(vr_json_document *document, const char *key,
                               const vr_json_document *source, vr_json_value value,
                               vr_error *error);
/* Copy a serde_json::Value projection, recursively last decoded key wins;
 * missing source Value is JSON null. Caller admits bounded whole frame. */
bool vr_json_object_copy_value_last(vr_json_document *document,const char *key,
    const vr_json_document *source,vr_json_value value,vr_error *error);
bool vr_json_values_equal(const vr_json_document *document, vr_json_value left,
                          vr_json_value right);
bool vr_json_object_set_string_array(vr_json_document *document, const char *key,
                                     const char *const values[],
                                     const size_t value_lengths[], size_t count,
                                     vr_error *error);
bool vr_json_object_remove(vr_json_document *document, const char *key,
                           vr_error *error);
bool vr_json_write(const vr_json_document *document, char **output,
                   size_t *output_length, vr_error *error);
bool vr_json_write_pretty(const vr_json_document *document, char **output,
                          size_t *output_length, vr_error *error);
/* Serializes recursively with lexicographically sorted object keys. */
bool vr_json_write_canonical(const vr_json_document *document, size_t max_bytes,
                             char **output, size_t *output_length,
                             vr_error *error);
/* Rust Value fingerprints require original numeric tokens, including -0. */
bool vr_json_canonicalize_serde(const char *input, size_t length, size_t limit,
                                char **output, size_t *output_length, vr_error *error);

#endif
