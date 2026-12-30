#ifndef VIDEOROLL_TRANSLATION_BATCH_H
#define VIDEOROLL_TRANSLATION_BATCH_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

/* Pure response rows. Length is authoritative, including embedded NULs.
 * Empty length denotes a missing translation. No model/file/DB effects. */
typedef struct {char *text;size_t length;} vr_translation_row;
typedef struct {vr_translation_row *rows;size_t count;} vr_translation_rows;
typedef struct {size_t start,end;} vr_translation_range;
void vr_translation_rows_clear(vr_translation_rows *rows);
/* Strict JSON object extraction shared by translation and video overview. */
yyjson_doc *vr_translation_response_object(const char *content,size_t length,vr_error *error);
bool vr_translation_parse(const char *content,size_t length,size_t count,
                          vr_translation_rows *rows,yyjson_doc **parsed,
                          vr_error *error);
bool vr_translation_repair(const char *content,size_t length,const vr_translation_rows *draft,
                           yyjson_val *issues,vr_translation_rows *out,vr_error *error);
/* A partial response can preserve valid rows, but cannot contribute
 * context_update/running summary even if a later repair fills its holes.
 * Call this on the original response before merging repaired rows. */
bool vr_translation_context_eligible(const vr_translation_rows *rows);
bool vr_translation_missing_runs(const vr_translation_rows *rows,size_t start,size_t end,
                                 vr_translation_range **runs,size_t *count,vr_error *error);

/* Caller-owned rows and lease/checkpoint are external. The plan manages only
 * ordered missing intervals, current requested width and subdivision budget.
 * After next(READY), caller must settle the active range exactly once; only
 * caller may update rows from independently validated original/repair output.
 * No asynchronous work, no network or checkpoint mutation. */
typedef struct vr_translation_adaptive vr_translation_adaptive;
typedef enum {VR_TRANSLATION_PLAN_ERROR=-1,VR_TRANSLATION_PLAN_DONE=0,VR_TRANSLATION_PLAN_READY=1} vr_translation_plan_status;
bool vr_translation_adaptive_start(const vr_translation_rows *rows,size_t preferred_width,
                                   bool auto_shrink,vr_translation_adaptive **plan,vr_error *error);
vr_translation_plan_status vr_translation_adaptive_next(vr_translation_adaptive *plan,
                                                        const vr_translation_rows *rows,vr_translation_range *range,
                                                        vr_error *error);
bool vr_translation_adaptive_after_error(vr_translation_adaptive *plan,bool recoverable,vr_error *error);
bool vr_translation_adaptive_after_repair(vr_translation_adaptive *plan,const vr_translation_rows *rows,vr_error *error);
size_t vr_translation_adaptive_width(const vr_translation_adaptive *plan);
void vr_translation_adaptive_free(vr_translation_adaptive *plan);
#endif
