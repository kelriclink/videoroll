#ifndef VR_PRIVATE_YOUTUBE_RSS_WIRE_H
#define VR_PRIVATE_YOUTUBE_RSS_WIRE_H

#include "egress_pinned_curl.h"
#include "youtube_direct_rss_transport.h"
#include <stdlib.h>
#include <strings.h>

#define RSS_BODY_MAX (2U*1024U*1024U)
#define FIELD_MAX 256U

typedef struct {
    vr_egress_target target;
    struct sockaddr_storage pin;
    const atomic_bool *cancel;
    int64_t deadline;
    bool (*allow_socket)(void *);
    void *socket_context;
    bool explicit_framing;
    CURL *curl;
    curl_socket_t fd;
    unsigned sockets,status,interim,fields;
    size_t header_bytes,used,body_capacity;
    unsigned char *body;
    uint64_t content_length;
    bool have_status,final,header_stop,overflow,unsafe,expired,have_length,have_chunked,cap_at_header;
} rss_connection;
static bool rss_active(rss_connection *c){
    if(c->unsafe||c->expired)return false;
    if(c->cancel&&atomic_load(c->cancel)){c->unsafe=true;return false;}
    int64_t now=now_ms();
    if(now<0){c->unsafe=true;return false;}
    if(now>=c->deadline){c->expired=true;return false;}
    return true;
}
static curl_socket_t rss_socket(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    rss_connection *c=opaque;
    if(!rss_active(c))return CURL_SOCKET_BAD;
    if(c->allow_socket&&(!c->allow_socket(c->socket_context)||!rss_active(c))){
        c->unsafe=true;return CURL_SOCKET_BAD;
    }
    curl_socket_t fd=pinned_socket(&c->pin,&c->sockets,&c->fd,purpose,a);
    /* Even a failed socket setup is not a verified ordinary feed error;
     * a rejected attempted replacement/address must never be hidden. */
    if(fd==CURL_SOCKET_BAD)c->unsafe=true;
    return fd;
}
static size_t rss_bad(rss_connection *c){c->unsafe=true;return 0;}
static size_t rss_header(char *p,size_t size,size_t nmemb,void *opaque){
    rss_connection *c=opaque;
    if(!rss_active(c))return 0;
    if(size&&nmemb>SIZE_MAX/size)return rss_bad(c);
    size_t wire=size*nmemb;
    if(c->final||wire<2U||wire>TRANSPORT_HEADER_MAX-c->header_bytes||
       p[wire-2U]!='\r'||p[wire-1U]!='\n'||memchr(p,0,wire))return rss_bad(c);
    c->header_bytes+=wire;
    size_t n=wire-2U;
    if(n>=5U&&!memcmp(p,"HTTP/",5U)){
        if(c->have_status||n<12U||(memcmp(p,"HTTP/1.1 ",9U)&&memcmp(p,"HTTP/1.0 ",9U))||
           p[9]<'1'||p[9]>'5'||p[10]<'0'||p[10]>'9'||p[11]<'0'||p[11]>'9'||
           (n>12U&&p[12]!=' '))return rss_bad(c);
        for(size_t k=13U;k<n;k++)if((unsigned char)p[k]<32U||(unsigned char)p[k]==127U)return rss_bad(c);
        c->status=(unsigned)(p[9]-'0')*100U+(unsigned)(p[10]-'0')*10U+(unsigned)(p[11]-'0');
        c->have_status=true;return wire;
    }
    if(!c->have_status)return rss_bad(c);
    if(!n){
        if(c->status<200U){
            if(c->explicit_framing&&(c->have_length||c->have_chunked))return rss_bad(c);
            if(c->status==101U||++c->interim>8U)return rss_bad(c);
            c->have_status=false;c->fields=0;c->have_length=false;c->have_chunked=false;c->content_length=0;return wire;
        }
        if(c->have_length&&c->have_chunked)return rss_bad(c);
        struct sockaddr_storage peer;
        if(!pinned_peer(c->curl,&c->target,&c->pin,c->sockets,c->fd,c->status,&peer))return rss_bad(c);
        if(c->explicit_framing&&c->status==204U&&(c->have_length||c->have_chunked))return rss_bad(c);
        if(c->explicit_framing&&c->status>=200U&&c->status<300U&&c->status!=204U&&
           !c->have_length&&!c->have_chunked)return rss_bad(c);
        c->final=true;
        /* Reqwest returns non-success before reading the body; no redirects,
         * no MIME gate, no parsing auth/cookie/Location response data. */
        if(c->status<200U||c->status>=300U){c->header_stop=true;return 0;}
        if(c->cap_at_header&&c->have_length&&c->content_length>c->body_capacity){c->overflow=true;return 0;}
        return wire;
    }
    if(++c->fields>FIELD_MAX)return rss_bad(c);
    size_t colon=0;while(colon<n&&p[colon]!=':'){
        if(!header_name_byte((unsigned char)p[colon]))return rss_bad(c);
        ++colon;
    }
    if(!colon||colon==n)return rss_bad(c);
    for(size_t k=colon+1U;k<n;k++){
        unsigned char ch=(unsigned char)p[k];
        if((ch<32U&&ch!=9U)||ch==127U)return rss_bad(c);
    }
    size_t lo=colon+1U,hi=n;
    while(lo<hi&&(p[lo]==' '||p[lo]=='\t'))++lo;
    while(hi>lo&&(p[hi-1U]==' '||p[hi-1U]=='\t'))--hi;
    /* Conservative H1 framing: no repeated or conflicting length/coding,
     * no coding chain, no trailers. Curl handles wire chunk decoding, not
     * entity content decoding. Hold ambiguous cases before any body. */
    if(colon==14U&&!strncasecmp(p,"content-length",14U)){
        if(c->have_length||c->have_chunked||lo==hi)return rss_bad(c);
        uint64_t length=0;for(size_t k=lo;k<hi;k++){
            if(p[k]<'0'||p[k]>'9')return rss_bad(c);
            unsigned digit=(unsigned)(p[k]-'0');
            if(length>(UINT64_MAX-digit)/10U)return rss_bad(c);
            length=length*10U+digit;
        }
        c->have_length=true;c->content_length=length;
    }else if(colon==17U&&!strncasecmp(p,"transfer-encoding",17U)){
        if(c->have_length||c->have_chunked||hi-lo!=7U||strncasecmp(p+lo,"chunked",7U))return rss_bad(c);
        c->have_chunked=true;
    }
    return wire;
}
static size_t rss_body(char *p,size_t size,size_t nmemb,void *opaque){
    rss_connection *c=opaque;
    if(!rss_active(c))return 0;
    if((size&&nmemb>SIZE_MAX/size)||!c->final||c->header_stop||c->overflow)return rss_bad(c);
    size_t n=size*nmemb;
    if(n>c->body_capacity-c->used){c->overflow=true;return 0;}
    if(n)memcpy(c->body+c->used,p,n);
    c->used+=n;return n;
}
static int rss_progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t d,curl_off_t f){
    (void)a;(void)b;(void)d;(void)f;return rss_active(opaque)?0:1;
}
static bool rss_target(const vr_youtube_subscription_intent *intent,vr_egress_target *target){
    if(!intent||intent->phase!=VR_SUB_RSS)return false;
    if(strnlen(intent->canonical_type,sizeof(intent->canonical_type))==sizeof(intent->canonical_type)||
       strnlen(intent->derived_url,sizeof(intent->derived_url))==sizeof(intent->derived_url))return false;
    const char *kind=intent->canonical_type;
    if(strcmp(kind,"channel")&&strcmp(kind,"playlist"))return false;
    const char *id=intent->canonical_id;size_t n=strnlen(id,sizeof(intent->canonical_id));
    if(n<8U||n>128U)return false;
    for(size_t i=0;i<n;i++){
        unsigned char ch=(unsigned char)id[i];
        if(!((ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='_'||ch=='-'))return false;
    }
    char url[256];
    int written=snprintf(url,sizeof(url),"https://www.youtube.com/feeds/videos.xml?%s=%s",
        !strcmp(kind,"channel")?"channel_id":"playlist_id",id);
    vr_egress_rejection rejection={0};
    return written>0&&(size_t)written<sizeof(url)&&!strcmp(url,intent->derived_url)&&
        vr_egress_target_candidate(url,(size_t)written,target,&rejection)&&target->https&&!target->literal&&
        target->port==443&&!strcmp(target->host,"www.youtube.com")&&!strcmp(target->canonical_url,url);
}
static rss_wire_outcome rss_exchange(const vr_egress_target *target,const struct sockaddr_storage *pin,
    int64_t deadline,const atomic_bool *cancel,const char *ua_override,
    bool (*allow_socket)(void *),void *socket_context,
    vr_source_provider_delivery *delivery,unsigned char **owned_body){
    static const char ua[]="Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
    rss_connection c={.target=*target,.pin=*pin,.deadline=deadline,.cancel=cancel,.fd=CURL_SOCKET_BAD,.body_capacity=RSS_BODY_MAX};
    c.allow_socket=allow_socket;c.socket_context=socket_context;c.explicit_framing=allow_socket!=NULL;
    struct curl_slist *resolved=NULL;
    rss_wire_outcome result=RSS_HELD;
    if(!rss_active(&c)||!vr_egress_public_address(pin))return c.expired&&!c.explicit_framing?RSS_TRANSFER_FAILED:RSS_HELD;
    c.body=malloc(RSS_BODY_MAX);if(!c.body)goto done;
    c.curl=curl_easy_init();if(!c.curl||!fixed_resolve_list(target,pin,&resolved))goto done;
    int64_t now=now_ms();if(now<0||now>=deadline||deadline-now>20000)goto done;
    long remaining=(long)(deadline-now);
#define RSS_OPT(k,v) do{if(curl_easy_setopt(c.curl,k,v)!=CURLE_OK)goto done;}while(0)
    RSS_OPT(CURLOPT_URL,target->canonical_url);RSS_OPT(CURLOPT_HTTPGET,1L);
    RSS_OPT(CURLOPT_PROTOCOLS_STR,"https");RSS_OPT(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    RSS_OPT(CURLOPT_FOLLOWLOCATION,0L);RSS_OPT(CURLOPT_PROXY,"");RSS_OPT(CURLOPT_NOPROXY,"*");
    RSS_OPT(CURLOPT_NETRC,CURL_NETRC_IGNORED);RSS_OPT(CURLOPT_UNRESTRICTED_AUTH,0L);
    RSS_OPT(CURLOPT_HTTPAUTH,(long)CURLAUTH_NONE);RSS_OPT(CURLOPT_PROXYAUTH,(long)CURLAUTH_NONE);
    RSS_OPT(CURLOPT_SSL_VERIFYPEER,1L);RSS_OPT(CURLOPT_SSL_VERIFYHOST,2L);
    RSS_OPT(CURLOPT_FRESH_CONNECT,1L);RSS_OPT(CURLOPT_FORBID_REUSE,1L);
    RSS_OPT(CURLOPT_RESOLVE,resolved);RSS_OPT(CURLOPT_OPENSOCKETFUNCTION,rss_socket);RSS_OPT(CURLOPT_OPENSOCKETDATA,&c);
    RSS_OPT(CURLOPT_USERAGENT,ua_override?ua_override:ua);RSS_OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
    RSS_OPT(CURLOPT_PATH_AS_IS,1L);RSS_OPT(CURLOPT_HTTP_CONTENT_DECODING,0L);
    RSS_OPT(CURLOPT_NOSIGNAL,1L);RSS_OPT(CURLOPT_CONNECTTIMEOUT_MS,remaining);RSS_OPT(CURLOPT_TIMEOUT_MS,remaining);
    RSS_OPT(CURLOPT_HEADERFUNCTION,rss_header);RSS_OPT(CURLOPT_HEADERDATA,&c);
    RSS_OPT(CURLOPT_WRITEFUNCTION,rss_body);RSS_OPT(CURLOPT_WRITEDATA,&c);
    RSS_OPT(CURLOPT_NOPROGRESS,0L);RSS_OPT(CURLOPT_XFERINFOFUNCTION,rss_progress);RSS_OPT(CURLOPT_XFERINFODATA,&c);
#undef RSS_OPT
    if(!rss_active(&c))goto done;
    CURLcode rc=curl_easy_perform(c.curl);
    if(c.unsafe||(cancel&&atomic_load(cancel)))goto done;
    int64_t completed=now_ms();if(completed<0)goto done;
    if(completed>=deadline)c.expired=true;
    if(c.header_stop&&c.final&&!c.overflow&&!c.expired&&rc==CURLE_WRITE_ERROR){
        delivery->transfer_completed=true;delivery->http_status=c.status;result=RSS_DELIVERY_READY;
    }else if(c.final&&!c.header_stop&&!c.overflow&&!c.expired&&rc==CURLE_OK){
        if(c.have_length&&c.content_length!=(uint64_t)c.used)goto done;
        delivery->transfer_completed=true;delivery->http_status=c.status;delivery->body=c.body;delivery->body_length=c.used;
        *owned_body=c.body;c.body=NULL;result=RSS_DELIVERY_READY;
    }else if(c.final&&!c.header_stop&&((c.overflow&&rc==CURLE_WRITE_ERROR)||
              (!c.explicit_framing&&(rc==CURLE_PARTIAL_FILE||rc==CURLE_RECV_ERROR||
               rc==CURLE_OPERATION_TIMEDOUT||(c.expired&&rc==CURLE_ABORTED_BY_CALLBACK))))){
        result=RSS_TRANSFER_FAILED; /* explicit overflow; draft also permits read errors */
    }else if(!c.final&&!c.have_status&&!c.header_stop&&c.sockets==1U&&
             (rc==CURLE_COULDNT_CONNECT||rc==CURLE_OPERATION_TIMEDOUT)){
        result=RSS_TRANSFER_FAILED; /* exact public pinned attempt, no response */
    }
done:
    if(c.curl)curl_easy_cleanup(c.curl);
    curl_slist_free_all(resolved);free(c.body);
    return result;
}

#endif
