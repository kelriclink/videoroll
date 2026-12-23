#ifndef VIDEOROLL_TRANSLATION_GLOSSARY_H
#define VIDEOROLL_TRANSLATION_GLOSSARY_H
#include "videoroll/translation_batch.h"
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

/* Pure glossary/grounding helpers; do not persist or invoke agents/models. */
bool vr_translation_glossary_validate(yyjson_val *glossary,vr_error *error);
bool vr_translation_glossary_contains(yyjson_val *glossary,const char *term,size_t length,bool *contains,vr_error *error);
bool vr_translation_mentions(const char *source,size_t source_length,const char *needle,size_t needle_length,
                             bool *mentions,vr_error *error);
bool vr_translation_constraints(const vr_translation_rows *batch,yyjson_val *glossary,yyjson_val *memory,
                                 yyjson_mut_doc **out,vr_error *error);
/* Clone memory, filtering lower-priority terminology/characters that conflict
 * with explicit glossary keys or aliases. No mutation of caller's input. */
bool vr_translation_protect_glossary(const char *memory,size_t memory_length,yyjson_val *glossary,
                                     yyjson_mut_doc **out,vr_error *error);
#endif
