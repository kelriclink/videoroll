#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_fetch_lifecycle.h"
#include <curl/curl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FIELD_MAX 256U
typedef struct {
    vr_egress_response_field fields[FIELD_MAX];
    size_t used;
} owned_headers;
struct vr_egress_lifecycle {
    vr_egress_life_state phase;
    vr_egress_fetch_payload payload;
    vr_egress_target target;
    struct sockaddr_storage pin;
    char current[VR_EGRESS_URL_LIMIT+1U]; /* original first URL vs normalized subsequent URL */
    size_t current_len;
    int64_t deadline;
    unsigned hop,code;
    owned_headers headers;
    vr_egress_response_body body;
    char *answer;
    vr_egress_fetch_error terminal;
};
static bool authorized(const vr_egress_lifecycle_gate *g){
#if defined(VR_EGRESS_REVIEWED_LIFECYCLE_FIXTURE_ONLY) && VR_EGRESS_REVIEWED_LIFECYCLE_FIXTURE_ONLY == 1
    return g&&g->trusted_raw_target&&g->ordered_internal_auth&&g->isolated_synthetic_events;
#else
    (void)g;return false;
#endif
}
static bool error(vr_egress_fetch_error *e,unsigned status,const char *detail){
    if(e)*e=(vr_egress_fetch_error){status,detail};
    return false;
}
static void clear_headers(owned_headers *h){
    for(size_t i=0;i<h->used;i++){
        free((void*)h->fields[i].name);free((void*)h->fields[i].value);
    }
    memset(h,0,sizeof(*h));
}
static bool fail(vr_egress_lifecycle *s,vr_egress_fetch_error *e,unsigned status,const char *detail){
    if(s&&s->phase!=VR_EGRESS_LIFE_FAILED){
        s->terminal=(vr_egress_fetch_error){status,detail};
        s->phase=VR_EGRESS_LIFE_FAILED;
        memset(&s->pin,0,sizeof(s->pin));
        clear_headers(&s->headers);vr_egress_response_body_clear(&s->body);
        free(s->answer);s->answer=NULL;
    }
    if(s&&s->terminal.status)return error(e,s->terminal.status,s->terminal.detail);
    return error(e,status,detail);
}
static bool failed(vr_egress_lifecycle *s,vr_egress_fetch_error *e){return fail(s,e,502U,"egress fetch failed");}
static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||t.tv_sec>INT64_MAX/1000-1)return -1;
    return (int64_t)t.tv_sec*1000+(int64_t)(t.tv_nsec/1000000L);
}
static bool alive(vr_egress_lifecycle *s,vr_egress_fetch_error *e){
    if(!s)return failed(NULL,e);
    if(s->phase==VR_EGRESS_LIFE_FAILED)return fail(s,e,s->terminal.status,s->terminal.detail);
    int64_t now=now_ms();
    if(now<0||now>=s->deadline)return failed(s,e);
    if(e)*e=(vr_egress_fetch_error){200U,NULL};
    return true;
}
bool vr_egress_lifecycle_begin(const vr_egress_lifecycle_gate *gate,const char *raw,size_t len,
    vr_egress_lifecycle **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(NULL,e);
    if(!authorized(gate))return error(e,501U,"C egress fetch is not migrated yet");
    /* Existing typed body parser enforces 32 KiB before any target operation,
     * original request defaults/limits/header typing. No DNS in this stage. */
    vr_egress_lifecycle *s=calloc(1,sizeof(*s));
    if(!s)return failed(NULL,e);
    vr_egress_fetch_error rejected;
    if(!vr_egress_fetch_parse(raw,len,&s->payload,&rejected)){
        vr_egress_lifecycle_free(s);return error(e,rejected.status,rejected.detail);
    }
    int64_t now=now_ms();
    int64_t duration=(int64_t)(s->payload.timeout*1000.0);
    if(now<0||duration<100||duration>60000||now>INT64_MAX-duration){
        vr_egress_lifecycle_free(s);return failed(NULL,e);
    }
    s->deadline=now+duration;
    vr_egress_rejection denial;
    if(!vr_egress_target_candidate(s->payload.url,s->payload.url_len,&s->target,&denial)){
        vr_egress_lifecycle_free(s);return error(e,denial.status,denial.detail);
    }
    memcpy(s->current,s->payload.url,s->payload.url_len);s->current_len=s->payload.url_len;
    /* Preserve trimmed allowlisted defaults + explicit safe header overrides,
     * drop arbitrary fields and all Connection nominations before any seam. */
    vr_egress_fetch_safe_headers(&s->payload);
    if(!vr_egress_response_body_init(&s->body,(size_t)s->payload.max_bytes)){
        vr_egress_lifecycle_free(s);return failed(NULL,e);
    }
    s->phase=VR_EGRESS_LIFE_NEEDS_ANSWERS;
    if(!alive(s,e)){vr_egress_lifecycle_free(s);return false;}
    *out=s;return true;
}
vr_egress_life_state vr_egress_lifecycle_state(const vr_egress_lifecycle *s){return s?s->phase:VR_EGRESS_LIFE_FAILED;}
bool vr_egress_lifecycle_hop(vr_egress_lifecycle *s,vr_egress_hop_view *view,vr_egress_fetch_error *e){
    if(!view)return failed(s,e);
    memset(view,0,sizeof(*view));
    if(!alive(s,e))return false;
    if(s->phase!=VR_EGRESS_LIFE_NEEDS_ANSWERS&&s->phase!=VR_EGRESS_LIFE_NEEDS_PEER_HEADERS)return failed(s,e);
    int64_t now=now_ms();
    if(now<0||now>=s->deadline)return failed(s,e);
    *view=(vr_egress_hop_view){&s->target,s->payload.fields,s->payload.count,
        s->phase==VR_EGRESS_LIFE_NEEDS_PEER_HEADERS?&s->pin:NULL,s->deadline-now,s->hop};
    return true;
}
bool vr_egress_lifecycle_answers(vr_egress_lifecycle *s,unsigned hop,const struct sockaddr_storage *list,size_t n,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||s->phase!=VR_EGRESS_LIFE_NEEDS_ANSWERS)return failed(s,e);
    struct sockaddr_storage selected;
    vr_egress_rejection denial;
    if(s->target.literal){
        if(list||n)return failed(s,e); /* no resolver for literals */
        list=&s->target.address;n=1U;
    }
    if(!vr_egress_validate_answers(&s->target,list,n,&selected,&denial))return fail(s,e,denial.status,denial.detail);
    if(!alive(s,e))return false;
    s->pin=selected;s->phase=VR_EGRESS_LIFE_NEEDS_PEER_HEADERS;
    return true;
}
static bool same_peer(const struct sockaddr_storage *a,const struct sockaddr_storage *b){
    if(!a||!b||a->ss_family!=b->ss_family)return false;
    if(a->ss_family==AF_INET){
        struct sockaddr_in x,y;memcpy(&x,a,sizeof(x));memcpy(&y,b,sizeof(y));
        return x.sin_port==y.sin_port&&x.sin_addr.s_addr==y.sin_addr.s_addr;
    }
    if(a->ss_family==AF_INET6){
        struct sockaddr_in6 x,y;memcpy(&x,a,sizeof(x));memcpy(&y,b,sizeof(y));
        return x.sin6_port==y.sin6_port&&!x.sin6_scope_id&&!y.sin6_scope_id&&
            !memcmp(&x.sin6_addr,&y.sin6_addr,sizeof(x.sin6_addr));
    }
    return false;
}
/* Conservative relative/absolute location join. Explicitly reject ambiguous
 * raw bytes/schemes/authority BEFORE curl can normalize them; final candidate
 * is parsed/validated from exactly the resolved URL. No client or dial. */
static bool redirect_join(vr_egress_lifecycle *s,const vr_egress_response_field *location,vr_egress_fetch_error *e){
    if(!location||location->value_len>VR_EGRESS_URL_LIMIT)return fail(s,e,403U,"egress redirect URL invalid");
    char raw[VR_EGRESS_URL_LIMIT+1U];
    size_t n=location->value_len;
    for(size_t i=0;i<n;i++){
        unsigned char c=location->value[i];
        if(c<=0x20U||c>=0x7fU||c=='\\'||c=='#')return fail(s,e,403U,"egress redirect URL invalid");
        raw[i]=(char)c;
    }
    raw[n]=0;
    /* Absolute/scheme-relative destinations are checked before normalization
     * as well. Relative path colon in first segment could be a scheme. */
    const char *first=strpbrk(raw,"/:?");
    bool absolute=first&&*first==':',relative_authority=n>=2U&&raw[0]=='/'&&raw[1]=='/';
    vr_egress_target candidate;
    vr_egress_rejection denied;
    char input[VR_EGRESS_URL_LIMIT+1U];
    if(absolute){
        if(!vr_egress_target_candidate(raw,n,&candidate,&denied))return fail(s,e,denied.status,denied.detail);
    }else if(relative_authority){
        const char *scheme=s->target.https?"https:":"http:";size_t z=strlen(scheme);
        if(n>VR_EGRESS_URL_LIMIT-z)return fail(s,e,403U,"egress redirect URL invalid");
        memcpy(input,scheme,z);memcpy(input+z,raw,n+1U);
        if(!vr_egress_target_candidate(input,z+n,&candidate,&denied))return fail(s,e,denied.status,denied.detail);
    }
    CURLU *url=curl_url();char *joined=NULL;
    bool ok=url&&curl_url_set(url,CURLUPART_URL,s->target.canonical_url,CURLU_DISALLOW_USER)==CURLUE_OK&&
        (!n||curl_url_set(url,CURLUPART_URL,raw,CURLU_DISALLOW_USER)==CURLUE_OK)&&
        curl_url_get(url,CURLUPART_URL,&joined,0U)==CURLUE_OK;
    if(!ok){curl_free(joined);if(url)curl_url_cleanup(url);return fail(s,e,403U,"egress redirect URL invalid");}
    size_t size=strlen(joined);
    ok=vr_egress_target_candidate(joined,size,&candidate,&denied);
    if(ok){
        memcpy(s->current,joined,size+1U);s->current_len=size;s->target=candidate;
    }
    curl_free(joined);curl_url_cleanup(url);
    if(!ok)return fail(s,e,denied.status,denied.detail);
    if(!alive(s,e))return false;
    memset(&s->pin,0,sizeof(s->pin));++s->hop;s->phase=VR_EGRESS_LIFE_NEEDS_ANSWERS;
    return true;
}
static bool copy_headers(owned_headers *out,const vr_egress_response_field *fields,size_t count){
    /* Shared header plan already proves count and aggregate bounds. */
    for(size_t i=0;i<count;i++){
        char *name=malloc(fields[i].name_len+1U);
        unsigned char *value=malloc(fields[i].value_len+1U);
        if(!name||!value){free(name);free(value);clear_headers(out);return false;}
        memcpy(name,fields[i].name,fields[i].name_len);name[fields[i].name_len]=0;
        memcpy(value,fields[i].value,fields[i].value_len);value[fields[i].value_len]=0;
        out->fields[out->used++]=(vr_egress_response_field){name,fields[i].name_len,value,fields[i].value_len};
    }
    return true;
}
static bool project(vr_egress_lifecycle *s,const vr_egress_response_field *fields,size_t count,vr_egress_fetch_error *e){
    vr_egress_fetch_error denied;
    if(!vr_egress_response_project(s->code,s->current,s->current_len,fields,count,s->hop,s->payload.redirects,&s->body,&s->answer,&denied))
        return fail(s,e,denied.status,denied.detail);
    if(!alive(s,e))return false;
    memset(&s->pin,0,sizeof(s->pin));clear_headers(&s->headers);vr_egress_response_body_clear(&s->body);
    s->phase=VR_EGRESS_LIFE_COMPLETE;return true;
}
bool vr_egress_lifecycle_headers(vr_egress_lifecycle *s,unsigned hop,const struct sockaddr_storage *peer,
    bool original_authority_verified,unsigned status,const vr_egress_response_field *fields,size_t count,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||s->phase!=VR_EGRESS_LIFE_NEEDS_PEER_HEADERS)return failed(s,e);
    if(!same_peer(&s->pin,peer))return fail(s,e,403U,"egress socket peer does not match verified IP");
    if(!original_authority_verified)return failed(s,e);
    if(status<200U||status>599U)return failed(s,e); /* final status only; no 1xx/trailers */
    vr_egress_headers_plan plan;const vr_egress_response_field *location=NULL;vr_egress_fetch_error denied;
    if(!vr_egress_response_header_plan(status,fields,count,s->hop,s->payload.redirects,&plan,&location,&denied))
        return fail(s,e,denied.status,denied.detail);
    if(plan==VR_EGRESS_HEADERS_REDIRECT)return redirect_join(s,location,e);
    s->code=status;
    if(plan==VR_EGRESS_HEADERS_EMPTY)return project(s,fields,count,e);
    if(!copy_headers(&s->headers,fields,count))return failed(s,e);
    if(!alive(s,e))return false;
    s->phase=VR_EGRESS_LIFE_BODY;return true;
}
bool vr_egress_lifecycle_chunk(vr_egress_lifecycle *s,unsigned hop,const unsigned char *bytes,size_t len,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||s->phase!=VR_EGRESS_LIFE_BODY||!vr_egress_response_body_append(&s->body,bytes,len))return failed(s,e);
    if(s->body.truncated)s->phase=VR_EGRESS_LIFE_LIMIT_STOP;
    return alive(s,e);
}
bool vr_egress_lifecycle_finish(vr_egress_lifecycle *s,unsigned hop,vr_egress_end end,vr_egress_fetch_error *e){
    if(!alive(s,e))return false;
    if(hop!=s->hop||!((s->phase==VR_EGRESS_LIFE_BODY&&end==VR_EGRESS_END_EOF)||
        (s->phase==VR_EGRESS_LIFE_LIMIT_STOP&&end==VR_EGRESS_END_LIMIT_ABORT)))return failed(s,e);
    return project(s,s->headers.fields,s->headers.used,e);
}
bool vr_egress_lifecycle_take(vr_egress_lifecycle *s,char **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(s,e);
    if(!alive(s,e))return false;
    if(s->phase!=VR_EGRESS_LIFE_COMPLETE||!s->answer)return failed(s,e);
    *out=s->answer;s->answer=NULL;return true;
}
void vr_egress_lifecycle_cancel(vr_egress_lifecycle *s){if(s)(void)failed(s,NULL);}
void vr_egress_lifecycle_free(vr_egress_lifecycle *s){
    if(!s)return;
    clear_headers(&s->headers);vr_egress_response_body_clear(&s->body);
    vr_egress_fetch_clear(&s->payload);free(s->answer);free(s);
}
