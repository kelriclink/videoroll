#ifndef VIDEOROLL_EGRESS_FETCH_CONTRACT_H
#define VIDEOROLL_EGRESS_FETCH_CONTRACT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* Offline original FetchRequest projection, NOT a destination or transport
 * admission decision. Unknown harmless original headers are represented for
 * comparison only. The existing stricter egress_policy must still gate any
 * future transport, including hop-by-hop and credential stripping. */
typedef struct {char *name;char *value;} vr_egress_fetch_field;
typedef struct {
    char *url;
    size_t url_len;
    double timeout;
    uint64_t max_bytes;
    uint8_t redirects;
    size_t count;
    unsigned nominated; /* private bitmask of all raw Connection fields */
    vr_egress_fetch_field fields[18];
} vr_egress_fetch_payload;
typedef struct {unsigned status;const char *detail;} vr_egress_fetch_error;
bool vr_egress_fetch_parse(const char *,size_t,vr_egress_fetch_payload *,vr_egress_fetch_error *);
/* Conservative output-only allowlist: drop all custom fields and every
 * field nominated by ANY original Connection value. Does not replace
 * full strict request/destination admission. */
void vr_egress_fetch_safe_headers(vr_egress_fetch_payload *);
void vr_egress_fetch_clear(vr_egress_fetch_payload *);
#endif
