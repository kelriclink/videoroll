#ifndef VIDEOROLL_V2_PARITY_METADATA_DRAFT_H
#define VIDEOROLL_V2_PARITY_METADATA_DRAFT_H
#include <stdbool.h>
#include <stddef.h>
/* Opaque protected V2 ingress owner. No active mint or caller-controlled
 * authority. A true result owns an allocated body; caller frees it. */
typedef struct vr_v2_parity_owner vr_v2_parity_owner;
typedef struct {
    unsigned status;
    char *body;
    size_t length;
} vr_v2_parity_result;
/* Original frozen Rust source metadata only, never C verification. */
bool vr_v2_parity_metadata_draft(const vr_v2_parity_owner *, vr_v2_parity_result *);
#endif
