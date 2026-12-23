#define _POSIX_C_SOURCE 200809L
#include "videoroll/desktop_grants_policy.h"
#include "videoroll/crypto.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static vr_desktop_span span(yyjson_val *v) {
    return (vr_desktop_span){yyjson_get_str(v),yyjson_get_len(v)};
}
static vr_desktop_span field(yyjson_val *v,const char *k) {return span(yyjson_obj_get(v,k));}
static const char *result(vr_desktop_result r) {
    static const char *const names[]={"ok","too_large","invalid_payload","resource_length","unsupported_type","invalid_uuid",
      "path_forbidden","grant_required","resource_invalid","grant_invalid","internal"};
    return (unsigned)r<sizeof(names)/sizeof(names[0])?names[r]:"internal";
}
static const char *decision(vr_desktop_fence f) {
    static const char *const names[]={"deny","expire","revoke","exhausted","static","consume_active","consume_final"};
    return (unsigned)f<sizeof(names)/sizeof(names[0])?names[f]:"internal";
}
static void run(yyjson_val *v) {
    const char *op=yyjson_get_str(yyjson_obj_get(v,"op"));
    if(!op){puts("{}");return;}
    if(!strcmp(op,"create")){
        vr_desktop_request r;
        vr_desktop_result code=vr_desktop_create_parse(field(v,"body"),&r);
        if(code==VR_DESKTOP_OK)printf("{\"result\":\"ok\",\"kind\":\"%s\",\"resource\":\"%s\"}\n",vr_desktop_kind_name(r.kind),r.resource);
        else printf("{\"result\":\"%s\"}\n",result(code));
    } else if(!strcmp(op,"scope")){
        vr_desktop_scope scope;
        vr_desktop_result code=vr_desktop_scope_parse(field(v,"uri"),field(v,"grant"),field(v,"resource"),&scope);
        if(code==VR_DESKTOP_OK)printf("{\"result\":\"ok\",\"kind\":\"%s\",\"resource\":\"%s\",\"hash\":\"%s\",\"consume\":%s}\n",
            vr_desktop_kind_name(scope.kind),scope.resource,scope.token_hash,scope.consume?"true":"false");
        else printf("{\"result\":\"%s\"}\n",result(code));
        vr_crypto_clear(&scope,sizeof(scope));
    } else if(!strcmp(op,"cookie")){
        vr_desktop_span headers[128],value;size_t n=0;
        yyjson_val *array=yyjson_obj_get(v,"headers"),*item;
        yyjson_arr_iter it;
        if(yyjson_arr_iter_init(array,&it))while(n<128&&(item=yyjson_arr_iter_next(&it)))headers[n++]=span(item);
        char hash[65];
        if(vr_desktop_cookie_extract(headers,n,&value)&&vr_desktop_hash(value,hash))
            printf("{\"hash\":\"%s\",\"length\":%zu}\n",hash,value.length);
        else puts("null");
        vr_crypto_clear(hash,sizeof(hash));
    } else if(!strcmp(op,"hash")||!strcmp(op,"fingerprint")){
        char hash[65];
        bool ok=!strcmp(op,"hash")?vr_desktop_hash(field(v,"raw"),hash):vr_desktop_fingerprint(field(v,"raw"),hash);
        if(ok)printf("\"%s\"\n",hash);else puts("null");
        vr_crypto_clear(hash,sizeof(hash));
    } else if(!strcmp(op,"token")){
        char token[44];unsigned char decoded[32];size_t n=0;
        bool ok=vr_desktop_token_generate(token)&&strlen(token)==43U&&vr_crypto_base64url_decode(token,43U,decoded,32U,&n)&&n==32U;
        if(ok)for(size_t i=0;i<32U;i+=16U)if((decoded[i+6]&0xf0U)!=0x40U||(decoded[i+8]&0xc0U)!=0x80U)ok=false;
        puts(ok?"true":"false");vr_crypto_clear(token,sizeof(token));vr_crypto_clear(decoded,sizeof(decoded));
    } else if(!strcmp(op,"fence")) {
        vr_desktop_scope scope={0};vr_desktop_span kind=field(v,"kind"),id=field(v,"id"),owner=field(v,"owner");
        scope.kind=kind.data&&kind.length==7U&&!memcmp(kind.data,"publish",7U)?VR_DESKTOP_PUBLISH:VR_DESKTOP_LOGIN;
        if(id.data&&id.length==36U)memcpy(scope.resource,id.data,36U);
        scope.consume=yyjson_get_bool(yyjson_obj_get(v,"consume"));
        int64_t next=-1;
        vr_desktop_fence f=vr_desktop_grant_fence(&scope,owner.data,yyjson_get_bool(yyjson_obj_get(v,"found")),
            field(v,"subject"),field(v,"status"),yyjson_get_bool(yyjson_obj_get(v,"expired")),field(v,"scope"),&next);
        printf("{\"decision\":\"%s\",\"count\":%lld}\n",decision(f),(long long)next);
    } else puts("{}");
}
int main(void) {
    char *line=NULL;size_t cap=0;ssize_t n;
    while((n=getline(&line,&cap,stdin))>=0){
        yyjson_doc *doc=yyjson_read(line,(size_t)n,0);
        if(!doc){puts("{}");continue;}
        run(yyjson_doc_get_root(doc));yyjson_doc_free(doc);
    }
    free(line);return 0;
}
