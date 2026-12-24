#ifndef VIDEOROLL_EMBEDDING_MANIFEST_FIXTURE_H
#define VIDEOROLL_EMBEDDING_MANIFEST_FIXTURE_H
#include <stddef.h>
#include <stdatomic.h>
/* Dormant synthetic manifest ledger after a successful response; injected
 * chunk lengths only and virtual create_new paths. No actual filesystem,
 * model, network, credentials, URL or live success receipt. Caller owns
 * internal JSON output only on OK; all failure reasons are static. */
const char *vr_embedding_manifest_fixture(const char *manifest,size_t manifest_len,
    const char *chunks,size_t chunks_len,const atomic_bool *cancelled,char **response);
#endif
