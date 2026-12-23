#ifndef VR_TRANSLATION_QUALITY_INTERNAL_H
#define VR_TRANSLATION_QUALITY_INTERNAL_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
typedef struct {char *text;size_t length,cap,chars;} normalized;
bool vr_quality_normalize(const char *text,size_t length,bool context,normalized *out,vr_error *error);
void vr_quality_normalized_clear(normalized *value);
void vr_quality_build_prefix(const normalized *needle,size_t *prefix);
#endif
