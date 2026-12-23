#ifndef VR_TRANSLATION_GROUNDING_INTERNAL_H
#define VR_TRANSLATION_GROUNDING_INTERNAL_H
#include "translation_quality_internal.h"
#include <yyjson.h>
typedef struct {normalized needle;size_t *prefix;bool ascii;} vr_ground_pattern;
bool vr_ground_pattern_init(const char *source,size_t length,vr_ground_pattern *pattern,vr_error *error);
void vr_ground_pattern_clear(vr_ground_pattern *pattern);
bool vr_ground_match(const normalized *hay,const vr_ground_pattern *pattern,size_t *work,bool *found,vr_error *error);
/* Canonical, shape/byte bounded arbitrary memory Value. Caller owns doc. */
yyjson_doc *vr_translation_memory_document(const char *raw,size_t length,vr_error *error);
bool vr_translation_memory_result_fits(yyjson_mut_doc *doc,vr_error *error);
#endif
