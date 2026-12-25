#ifndef VIDEOROLL_SUBTITLE_BROWSER_BRIDGE_H
#define VIDEOROLL_SUBTITLE_BROWSER_BRIDGE_H
#include "videoroll/config.h"
#include "videoroll/db.h"
/* Private immutable listener proof + owned worker request. No constructor,
 * no active route. Existing B116 classifier is only a dispatch intent. */
typedef struct vr_subtitle_browser_request vr_subtitle_browser_request;
typedef struct {
    unsigned status;const char *content_type,*allow,*body;
    char *owned_body; /* only this pointer released by clear */
    /* Actual model effect evidence is private to worker, not HTTP body.
     * Unknown-null retained is possible. Clear refuses uncertainty. */
    void *retained_model;
    unsigned retained_kind; /* 1 download, 2 delete, 3 upload (stream owns ticket), 4 diagnostic internal owner, 5 knowledge transaction/process owner, 6 model inventory owner */
    bool model_ownership_uncertain,model_effect_confirmed;
} vr_subtitle_browser_result;
void vr_subtitle_browser_result_clear(vr_subtitle_browser_result *);
/* Fresh zero-initialized empty result. Normal build refuses before input/auth/DB/IO.
 * Caller must own request until bounded off-reactor dispatch completes. */
void vr_subtitle_browser_dispatch(vr_db_pool *,const vr_config *,
    vr_subtitle_browser_request *,vr_subtitle_browser_result *);
/* Distinct owned knowledge worker; multipart up to 5MiB+16KiB never
 * routed through generic 2MiB JSON. Unknown/confirmed partial commits
 * are private evidence; never retry after either on transport failure. */
void vr_subtitle_browser_knowledge_dispatch(vr_db_pool *,const vr_config *,
    vr_subtitle_browser_request *,vr_subtitle_browser_result *);
/* Separate native scheduler pause worker, no constructor or active route.
 * Empty result required; mutation_attempted/commit_confirmed/uncertainty
 * are private evidence, retain owner and never replay after uncertainty. */
typedef struct {
    vr_subtitle_browser_result reply;
    bool mutation_attempted,commit_confirmed,ownership_uncertain;
} vr_subtitle_browser_queue_pause_result;
void vr_subtitle_browser_queue_pause_dispatch(vr_db_pool *,const vr_config *,
    vr_subtitle_browser_request *,vr_subtitle_browser_queue_pause_result *);
/* Existing-root model inventory, separate private owner and no route
 * registration. Retained read/lock uncertainty is never a success. */
void vr_subtitle_browser_inventory_dispatch(vr_db_pool *,const vr_config *,
    vr_subtitle_browser_request *,vr_subtitle_browser_result *);
/* Separate streaming upload path; opaque private parser/worker state,
 * no constructor or producer. Not generic buffered JSON dispatch.
 * Caller initializes *stream=NULL and each result empty. Unknown
 * retains stream, never retry/clear; caller must poison owner domain. */
typedef struct vr_subtitle_browser_upload vr_subtitle_browser_upload;
typedef struct vr_subtitle_browser_upload_event vr_subtitle_browser_upload_event;
void vr_subtitle_browser_upload_begin(vr_db_pool *,const vr_config *,vr_subtitle_browser_request *,
    vr_subtitle_browser_upload **,vr_subtitle_browser_result *);
void vr_subtitle_browser_upload_feed(vr_subtitle_browser_upload **,vr_subtitle_browser_upload_event *,
    vr_subtitle_browser_result *);
void vr_subtitle_browser_upload_finish(vr_subtitle_browser_upload **,vr_subtitle_browser_upload_event *,
    vr_subtitle_browser_result *);
bool vr_subtitle_browser_upload_abort(vr_subtitle_browser_upload **);

/* B194 separately owned dictionary multipart receive, never model upload
 * or buffered generic dispatch. Raw listener/parser/worker proof unminted.
 * Every result starts empty. Archive and DB commit are distinct evidence;
 * observe before clear/release. Unknown retains exact **stream and root
 * authority; no retry, abort or release after uncertainty. */
typedef struct vr_subtitle_browser_dictionary_stream vr_subtitle_browser_dictionary_stream;
typedef struct vr_subtitle_browser_dictionary_event vr_subtitle_browser_dictionary_event;
typedef struct {
    vr_subtitle_browser_result reply;
    bool archive_confirmed,commit_confirmed,uncertain;
} vr_subtitle_browser_dictionary_result;
void vr_subtitle_browser_dictionary_result_clear(vr_subtitle_browser_dictionary_result *);
void vr_subtitle_browser_dictionary_begin(vr_db_pool *,const vr_config *,
    vr_subtitle_browser_request *,vr_subtitle_browser_dictionary_stream **,vr_subtitle_browser_dictionary_result *);
void vr_subtitle_browser_dictionary_feed(vr_subtitle_browser_dictionary_stream **,
    vr_subtitle_browser_dictionary_event *,vr_subtitle_browser_dictionary_result *);
void vr_subtitle_browser_dictionary_finish(vr_subtitle_browser_dictionary_stream **,
    vr_subtitle_browser_dictionary_event *,vr_subtitle_browser_dictionary_result *);
bool vr_subtitle_browser_dictionary_abort(vr_subtitle_browser_dictionary_stream **);
bool vr_subtitle_browser_dictionary_release(vr_subtitle_browser_dictionary_stream **);
#endif
