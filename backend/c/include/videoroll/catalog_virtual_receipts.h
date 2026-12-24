#ifndef VIDEOROLL_CATALOG_VIRTUAL_RECEIPTS_H
#define VIDEOROLL_CATALOG_VIRTUAL_RECEIPTS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VR_CVR_BUDGET UINT64_C(2097152)
/* Marker-only post-qualified response receipts, no actual provider, model,
 * URL, network, credentials, configuration, request, transport or I/O. */
typedef enum {
    VR_CVR_EMPTY_DATA,VR_CVR_SORTED_DATA,VR_CVR_MALFORMED,
    VR_CVR_SCHEMA,VR_CVR_MANY,VR_CVR_EMPTY_RAW
} vr_cvr_body;
typedef struct {bool read_ok;uint64_t length;} vr_cvr_chunk;
typedef struct {
    bool send_ok,has_length;
    uint64_t status,advertised_length;
    const vr_cvr_chunk *chunks;
    size_t chunk_count;
    vr_cvr_body body;
} vr_cvr_input;
typedef struct {
    size_t consumed;
    uint64_t filled;
    bool parsed;
    unsigned status;
    char *body; /* owned fictional projection */
} vr_cvr_result;

/* True for qualified complete virtual receipt. Never live HTTP. */
bool vr_catalog_virtual_receipts(const vr_cvr_input *in,vr_cvr_result *out);
#endif
