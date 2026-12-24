#ifndef VR_SNAPSHOT_REQUEST_TUPLE_H
#define VR_SNAPSHOT_REQUEST_TUPLE_H
#include <stdbool.h>
#include <stddef.h>
typedef struct {const char *data;size_t len;} vr_snapshot_text;
typedef struct {
    /* Already typed fictional request. NULL optional spans mean absent.
     * Embedding wrapper requires an injected successful prior config/root
     * selection premise, but no configuration or path is supplied. */
    bool typed,embedding_wrapper,prior_wrapper_qualified;
    vr_snapshot_text gate,engine,model,name,revision;
    bool force;
} vr_snapshot_request_input;
typedef struct {
    bool ready,force;
    unsigned status; /* 0 means internal ready or conservative hold, never HTTP success. */
    char detail[192];
    char repo[4097],name[97],revision[257];
} vr_snapshot_request_result;
/* Pure synthetic typed pre-filesystem materialization. No URL construction,
 * actual paths, environment/config, model, credentials, network or route. */
vr_snapshot_request_result vr_snapshot_request_tuple(const vr_snapshot_request_input *);
#endif
