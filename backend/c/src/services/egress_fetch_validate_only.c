#include "videoroll/egress_fetch_validate_only.h"
#include "videoroll/egress_policy.h"
vr_egress_fetch_error vr_egress_fetch_validate_only(const char *raw,size_t n){
    vr_egress_fetch_payload payload;
    vr_egress_fetch_error error;
    if(!vr_egress_fetch_parse(raw,n,&payload,&error))return error;
    vr_egress_target target;vr_egress_rejection rejected;
    bool syntactic=vr_egress_target_candidate(payload.url,payload.url_len,&target,&rejected);
    vr_egress_fetch_clear(&payload);
    /* Never return the candidate, its canonical URL, headers or IP. A
     * syntactic target is NOT a DNS verified endpoint or transport grant. */
    if(!syntactic)return (vr_egress_fetch_error){rejected.status,rejected.detail};
    return (vr_egress_fetch_error){501U,"C egress fetch is not migrated yet"};
}
