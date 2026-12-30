#ifndef VIDEOROLL_TRANSLATION_CHECKPOINT_H
#define VIDEOROLL_TRANSLATION_CHECKPOINT_H
#include "videoroll/error.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <yyjson.h>

/* Pure sub-batch context projection. start/end are zero-based, end exclusive.
 * Summary and JSON strings are length-aware. Caller owns returned document. */
bool vr_translation_sub_batch_context(const char *parent,size_t parent_length,size_t start,size_t end,
                                      const char *summary,size_t summary_length,yyjson_mut_doc **out,vr_error *error);

typedef enum {VR_TRANSLATION_CHECKPOINT_PARTIAL,VR_TRANSLATION_CHECKPOINT_FINAL,
              VR_TRANSLATION_CHECKPOINT_OVERVIEW} vr_translation_checkpoint_kind;
/* Invalid, stale, disabled, or oversized checkpoints are a normal miss:
 * returns true, accepted=false, out=NULL. No file access or writes. Accepted
 * document contains only original typed fields, including final defaults.
 * Caller supplies current expected fingerprint and row count; final revision
 * depends on parallelism. No lease/identity generation is performed here. */
bool vr_translation_checkpoint_restore(const char *raw,size_t length,vr_translation_checkpoint_kind kind,
                                       bool resume,unsigned parallelism,const char *fingerprint,size_t fingerprint_length,
                                       size_t row_count,bool *accepted,yyjson_mut_doc **out,vr_error *error);
bool vr_translation_checkpoint_new_partial(const char *fingerprint,size_t fingerprint_length,size_t row_count,
                                           yyjson_mut_doc **out,vr_error *error);
#endif
