#ifndef VIDEOROLL_SUBTITLE_MODEL_UPLOAD_DRAFT_H
#define VIDEOROLL_SUBTITLE_MODEL_UPLOAD_DRAFT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "videoroll/model_upload_operator.h"

/* Internal source-only upload controller. Only an independently verified
 * authenticated canonical raw target + real Multipart parser may construct
 * these facts; never deserialize credentials/authority booleans from JSON.
 * No route/adapter exists; begin always fails closed before allocation or IO. */
typedef struct {const char *data;size_t length;} vr_model_upload_text;
typedef struct {
    bool authenticated,canonical_raw_route,query_extracted,multipart_extracted;
    bool writes_enabled,first_field_present;
    vr_model_upload_text name,field,filename;
} vr_model_upload_admission;
typedef struct vr_model_upload_draft vr_model_upload_draft;

/* All calls serialized by the future owning request worker. cancel must
 * remain valid through finish/abort. Status 100=accepted/in progress;
 * Caller initializes ticket and response pointers to NULL. All other
 * statuses terminal; consume only confirmed cleanup. Unknown
 * retains ticket, never retry; caller must retain and poison owner domain.
 * Returned detail is a fixed borrowed diagnostic. */
unsigned int vr_model_upload_draft_begin(const vr_model_upload_admission *,
    const atomic_bool *cancel,vr_model_upload_draft **ticket,const char **detail);
/* Private operator authority absent, even explicit macro/flags cannot
 * activate. Typed admission is same as legacy, actual root owner only
 * supplied after independently qualified HTTP parser and auth. */
unsigned int vr_model_upload_draft_begin_qualified(const vr_model_upload_admission *,
    const vr_upload_operator_input *,int64_t monotonic_deadline,const atomic_bool *,
    vr_model_upload_draft **ticket,const char **detail);
bool vr_model_upload_draft_retained(const vr_model_upload_draft *);
/* No syscall: terminal uncertain handoff, detach borrowed cancel. */
void vr_model_upload_draft_retain_uncertain(vr_model_upload_draft *);
unsigned int vr_model_upload_draft_feed(vr_model_upload_draft **ticket,
    const unsigned char *chunk,size_t length,const char **detail);
unsigned int vr_model_upload_draft_finish(vr_model_upload_draft **ticket,
    bool first_field_complete,char **response,const char **detail);
/* Confirmed install evidence survives receipt/cleanup failure. Caller
 * initializes committed=false; never overwrite prior true evidence. */
unsigned int vr_model_upload_draft_finish_evidence(vr_model_upload_draft **ticket,
    bool first_field_complete,char **response,const char **detail,bool *committed);
void vr_model_upload_draft_abort(vr_model_upload_draft **ticket);
#endif
