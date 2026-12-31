#ifndef VIDEOROLL_BILIBILI_WIRE_DRAFT_H
#define VIDEOROLL_BILIBILI_WIRE_DRAFT_H
#include "videoroll/error.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
/* Internal qualified operator, not a request adapter. No implementation,
 * route or credential resolver is supplied. The compile gate is hard OFF. */
typedef enum {VR_BILI_WIRE_PREUPLOAD,VR_BILI_WIRE_INIT,VR_BILI_WIRE_PART,
    VR_BILI_WIRE_COMPLETE,VR_BILI_WIRE_OWNER,VR_BILI_WIRE_CREATE,VR_BILI_WIRE_EDIT,VR_BILI_WIRE_COVER,
    VR_BILI_WIRE_ACTIVITY,VR_BILI_WIRE_PREDICT} vr_bili_wire_stage;
typedef enum {VR_BILI_WIRE_HELD,VR_BILI_WIRE_OK,VR_BILI_WIRE_RATE_LIMITED,VR_BILI_WIRE_REJECTED,
    VR_BILI_WIRE_UNCERTAIN,VR_BILI_WIRE_DESC_REJECTED} vr_bili_wire_outcome;
typedef struct {
    /* Read-only revalidate exact current durable ownership and operation, selected
     * credentials/binding, gate and marker; for writes bind payload bytes
     * and prior actual stage receipt. Never accept client-provided callbacks. */
    bool (*authorize)(void *context,vr_bili_wire_stage,const struct stat *file,
        const char *document,size_t length,const atomic_bool *,vr_error *);
    /* Only actual qualified selected credential resolution, caller fills
     * fixed buffers; never fallback after selected failure. */
    bool (*credential)(void *context,char *cookie,size_t cookie_capacity,
        char *csrf,size_t csrf_capacity,const atomic_bool *,vr_error *);
    bool (*progress)(void *context,uint64_t completed,bool active,const atomic_bool *,vr_error *);
    void *context;
} vr_bili_wire_operator;
typedef struct {char filename[201];int64_t cid;char upload_id[1025];} vr_bili_wire_upload;
bool vr_bili_wire_predict(const vr_bili_wire_operator *,const vr_bili_wire_upload *,const char *title,
    const atomic_bool *,uint32_t *predicted,vr_error *);
/* FD retained by caller: authorized existing immutable regular file
 * with exact owned identity; never takes local path or opens a pathname. After attempted init every non-success is UNCERTAIN (non-replay). */
vr_bili_wire_outcome vr_bili_wire_upload_draft(const vr_bili_wire_operator *,int fd,const struct stat *expected,
    const char *basename,unsigned requested_workers,const atomic_bool *,vr_bili_wire_upload *,vr_error *);
/* Exact qualified owned cover FD, no pathname. After attempted POST all
 * non-success is uncertain; URL is an actual typed returned cover only. */
/* Exact independent cover controller readiness, not merely a flag or
 * supplied wire callback. No network or credential read. */
bool vr_bili_wire_cover_ready_draft(void);
bool vr_bili_wire_verify_activity(const vr_bili_wire_operator *,const char *meta,size_t length,
    const atomic_bool *,vr_error *);
vr_bili_wire_outcome vr_bili_wire_cover_draft(const vr_bili_wire_operator *,int fd,const struct stat *expected,
    const atomic_bool *,char **cover_url,vr_error *);
/* Caller supplies ONLY typed, canonical prepared payload from exact
 * current owner/actual upload receipts, without csrf; credential injected.
 * One application-level irreversible send attempt, never retry here; every non-success after attempt is UNCERTAIN. Caller must already have committed exact durable start marker; no raw upstream return. */
vr_bili_wire_outcome vr_bili_wire_create_draft(const vr_bili_wire_operator *,const char *document,size_t length,
    const atomic_bool *,char **verified_receipt,vr_error *);
vr_bili_wire_outcome vr_bili_wire_edit_draft(const vr_bili_wire_operator *,int64_t aid,const char *document,size_t length,
    const atomic_bool *,vr_error *);
/* Actual owner GET projected only append read fields for exact selected identity. No arbitrary endpoint. */
vr_bili_wire_outcome vr_bili_wire_owner_draft(const vr_bili_wire_operator *,int64_t aid,
    const atomic_bool *,char **owner,vr_error *);
#endif
