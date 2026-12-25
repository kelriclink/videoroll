#ifndef VIDEOROLL_EMBEDDING_MANIFEST_FIXTURE_H
#define VIDEOROLL_EMBEDDING_MANIFEST_FIXTURE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
/* Dormant synthetic manifest ledger after a successful response; injected
 * chunk lengths only and virtual create_new paths. No actual filesystem,
 * model, network, credentials, URL or live success receipt. Caller owns
 * internal JSON output only on OK; all failure reasons are static. */
const char *vr_embedding_manifest_fixture(const char *manifest,size_t manifest_len,
    const char *chunks,size_t chunks_len,const atomic_bool *cancelled,char **response);
/* General incremental offline manifest plan. Input is synthetic response JSON,
 * events are lengths/outcomes only. No actual I/O or byte content. Sole owner
 * serializes transitions. A NULL error means a valid state transition. */
typedef struct vr_embedding_manifest_plan vr_embedding_manifest_plan;
typedef struct {
    const char *path;
    size_t path_len,index;
    bool has_declared_size;
    uint64_t declared_size;
} vr_embedding_manifest_file;
const char *vr_embedding_manifest_begin(const char *,size_t,const atomic_bool *,vr_embedding_manifest_plan **);
bool vr_embedding_manifest_done(const vr_embedding_manifest_plan *);
const char *vr_embedding_manifest_next(vr_embedding_manifest_plan *,vr_embedding_manifest_file *);
const char *vr_embedding_manifest_response(vr_embedding_manifest_plan *,size_t index,bool upstream_ok,bool create_ok);
const char *vr_embedding_manifest_chunk(vr_embedding_manifest_plan *,size_t index,uint64_t n);
const char *vr_embedding_manifest_stream_failure(vr_embedding_manifest_plan *,size_t index,bool upstream);
const char *vr_embedding_manifest_sync(vr_embedding_manifest_plan *,size_t index,bool sync_ok);
const char *vr_embedding_manifest_take(vr_embedding_manifest_plan *,uint64_t *total,char **ledger);
void vr_embedding_manifest_free(vr_embedding_manifest_plan *);
#endif
