#include "videoroll/catalog_virtual_receipts.h"
#include "yyjson.h"
#include <unicode/utf8.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Build-only, digest-pinned pure parser fragment read from the existing C
 * source. Nothing from its loopback transport or live macro is compiled. */
#include "vr_catalog_payload_fixture.inc"

static const char *marker(vr_cvr_body body,char many[32768]){
    switch(body){
    case VR_CVR_EMPTY_DATA:return "{\"data\":[]}";
    case VR_CVR_SORTED_DATA:return
        "{\"data\":[{\"id\":\"fixture-z\",\"top_provider\":{\"context_length\":1000,\"max_completion_tokens\":200}},"
        "{\"id\":\"fixture-a\",\"context_window\":1000,\"max_output_tokens\":1000},"
        "{\"id\":\"fixture-a\",\"context_length\":500},{\"id\":\"fixture-b\",\"max_output_tokens\":\"800\"},"
        "{\"id\":\"fixture-empty\",\"max_model_len\":0},{\"id\":\"fixture-edge\",\"context_length\":\"9007199254740991\"},"
        "{\"id\":\"fixture-over\",\"max_output_tokens\":\"9007199254740992\"}]}";
    case VR_CVR_MALFORMED:return "{";
    case VR_CVR_SCHEMA:return "{\"not_data\":[]}";
    case VR_CVR_EMPTY_RAW:return "";
    case VR_CVR_MANY:{
        static const char prefix[]="{\"data\":[";
        size_t n=sizeof(prefix)-1U;
        memcpy(many,prefix,n);
        for(unsigned i=510;i>0;--i){
            int wrote=snprintf(many+n,32768U-n,"%s{\"id\":\"fixture-%03u\",\"context_length\":%u}",
                i==510?"":",",i-1U,i);
            if(wrote<0||(size_t)wrote>=32768U-n)return NULL;
            n+=(size_t)wrote;
        }
        static const char suffix[]="]}";
        if(sizeof(suffix)>32768U-n)return NULL;
        memcpy(many+n,suffix,sizeof(suffix));
        return many;
    }
    default:return NULL;
    }
}
static bool failure(vr_cvr_result *r,unsigned status,const char *detail){
    int code=reply(&r->body,(int)status,detail);
    if(!r->body)return false;
    r->status=(unsigned)code;return true;
}

bool vr_catalog_virtual_receipts(const vr_cvr_input *in,vr_cvr_result *out){
    if(!out)return false;
    *out=(vr_cvr_result){0};
    if(!in||in->body<VR_CVR_EMPTY_DATA||in->body>VR_CVR_EMPTY_RAW||
       in->chunk_count>8U||(in->chunk_count&&!in->chunks))return false;
    if(!in->send_ok)return failure(out,502U,"upstream temporarily unavailable");
    if(in->status<100U||in->status>999U)return false;
    if(in->status<200U||in->status>299U)return failure(out,502U,"upstream temporarily unavailable");
    if(in->has_length&&in->advertised_length>VR_CVR_BUDGET)
        return failure(out,400U,"invalid input: remote model catalog exceeds response budget");
    for(size_t i=0;i<in->chunk_count;++i){
        const vr_cvr_chunk *chunk=&in->chunks[i];
        ++out->consumed;
        if(!chunk->read_ok)return failure(out,502U,"upstream temporarily unavailable");
        /* Qualified length-only markers make original u64 addition safe;
         * arbitrary gigantic impossible allocations are held, not inferred. */
        if(chunk->length>VR_CVR_BUDGET+1U)return false;
        if(chunk->length>VR_CVR_BUDGET-out->filled)
            return failure(out,400U,"invalid input: remote model catalog exceeds response budget");
        out->filled+=chunk->length;
    }
    char many[32768];
    const char *raw=marker(in->body,many);
    if(!raw)return false;
    size_t n=strlen(raw);
    /* Virtual completed byte count covers the marker plus neutral trailing
     * spaces. No allocation of represented padding or actual response data. */
    if(out->filled<n)return false;
    out->parsed=true;
    int code=parse_models(raw,n,&out->body);
    if(!out->body)return false;
    out->status=(unsigned)code;
    return true;
}
