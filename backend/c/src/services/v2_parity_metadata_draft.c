#include "videoroll/v2_parity_metadata_draft.h"
#include <stdlib.h>
#include <string.h>
#include "v2_parity_metadata_generated.inc"

/* The future HTTP boundary must prove GET /api/v2/parity belongs to the
 * Rust-equivalent authenticated protected V2 router. No constructor or
 * authenticated route is present. An HTTP header cannot mint authority. */
static bool authorized(const vr_v2_parity_owner *owner){
    (void)owner;
    return false;
}

bool vr_v2_parity_metadata_draft(const vr_v2_parity_owner *owner, vr_v2_parity_result *out){
    if(!authorized(owner) || !out || out->status || out->body || out->length) return false;
    char *body=malloc(VR_RUST_PARITY_LENGTH+1U);
    if(!body) return false;
    size_t used=0;
    for(size_t i=0;i<sizeof(vr_rust_parity_fragments)/sizeof(vr_rust_parity_fragments[0]);i++){
        size_t n=strlen(vr_rust_parity_fragments[i]);
        if(n>VR_RUST_PARITY_LENGTH-used){free(body);return false;}
        memcpy(body+used,vr_rust_parity_fragments[i],n);used+=n;
    }
    if(used!=VR_RUST_PARITY_LENGTH || !authorized(owner)){free(body);return false;}
    body[used]=0;
    out->body=body;out->length=used;out->status=200;
    return true;
}
