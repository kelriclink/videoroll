#ifndef VIDEOROLL_TRANSLATION_QUALITY_H
#define VIDEOROLL_TRANSLATION_QUALITY_H
#include "videoroll/translation_batch.h"
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

/* Pure semantic numeric warning set, sorted and capped at 12. */
bool vr_translation_missing_numbers(const char *source,size_t source_length,const char *target,size_t target_length,
                                    yyjson_mut_doc **out,vr_error *error);
/* Pure issue classification with supplied hard/preferred constraints. Does not
 * generate glossary constraints or invoke repair/model/worker. Aggregate
 * issue/output, opaque source span bytes/nodes, scope IDs and linear search
 * work are limited. Any exceeded budget fails closed with out=NULL. */
bool vr_translation_quality_issues(const vr_translation_rows *source,const vr_translation_rows *target,
                                    yyjson_val *constraints,yyjson_mut_doc **out,vr_error *error);
bool vr_translation_quality_blocking(yyjson_val *issues);
#endif
