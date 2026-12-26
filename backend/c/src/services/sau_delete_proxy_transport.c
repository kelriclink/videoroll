#define _POSIX_C_SOURCE 200809L
#include "sau_delete_proxy_private.h"
#include "videoroll/crypto.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/json.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#define BODY_MAX (256U*1024U)
static int64_t now_ms(void){
    struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)?-1:(int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000LL;
}
bool vr_sau_delete_proxy_origin(const vr_config *cfg,uint16_t *port){
    static const char prefix[]="http://127.0.0.1:";
    const char *raw=cfg?cfg->social_publisher_url:NULL;
    if(!raw||!port||strncmp(raw,prefix,sizeof(prefix)-1U))return false;
    const char *p=raw+sizeof(prefix)-1U;unsigned int n=0;
    if(*p<'1'||*p>'9')return false;
    while(*p>='0'&&*p<='9'){unsigned int digit=(unsigned int)(*p-'0');
        if(n>(65535U-digit)/10U)return false;
        n=n*10U+digit;++p;
    }
    if(*p&&strcmp(p,"/"))return false;
    *port=(uint16_t)n;return n!=0U;
}
static bool uuid(const char *id){
    if(!id||strlen(id)!=36U)return false;
    for(size_t i=0;i<36U;i++){char c=id[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!strchr("0123456789abcdef",c))return false;
    }return true;
}
static bool header(const char *secret,char out[96]){
    static const unsigned char label[]="videoroll-internal-service:v1";
    static const char prefix[]="x-videoroll-internal-token: v1.",hex[]="0123456789abcdef";
    if(!secret)return false;
    size_t n=strnlen(secret,513U);
    if(n<16U||n>512U)return false;
    for(size_t i=0;i<n;++i)if((unsigned char)secret[i]<32U||(unsigned char)secret[i]>=127U)return false;
    unsigned char digest[32];
    if(!vr_crypto_hmac_sha256((const unsigned char*)secret,n,label,sizeof(label)-1U,digest))return false;
    memcpy(out,prefix,sizeof(prefix)-1U);
    size_t offset=sizeof(prefix)-1U;
    for(size_t i=0;i<32U;i++){out[offset+2U*i]=hex[digest[i]>>4U];out[offset+2U*i+1U]=hex[digest[i]&15U];}
    out[offset+64U]=0;vr_crypto_clear(digest,sizeof(digest));return true;
}
typedef struct{uint16_t port;const atomic_bool *cancel;int64_t deadline;char *body;size_t n;} call;
static bool active(const call *c){
    int64_t now=now_ms();return now>=0&&now<c->deadline&&c->cancel&&!atomic_load(c->cancel);
}
static curl_socket_t dial(void *opaque,curlsocktype purpose,struct curl_sockaddr *a){
    call *c=opaque;
    if(!active(c)||purpose!=CURLSOCKTYPE_IPCXN||a->socktype!=SOCK_STREAM||
       a->family!=AF_INET||a->addrlen!=sizeof(struct sockaddr_in))return CURL_SOCKET_BAD;
    const struct sockaddr_in *ip=(const struct sockaddr_in *)&a->addr;
    if(ntohl(ip->sin_addr.s_addr)!=INADDR_LOOPBACK||ntohs(ip->sin_port)!=c->port)return CURL_SOCKET_BAD;
    return socket(a->family,a->socktype|SOCK_CLOEXEC,a->protocol);
}
static size_t collect(char *p,size_t size,size_t count,void *opaque){
    call *c=opaque;
    if(!active(c)||(size&&count>SIZE_MAX/size))return 0;
    size_t n=size*count;
    if(n>BODY_MAX-c->n)return 0;
    memcpy(c->body+c->n,p,n);c->n+=n;return n;
}
static int progress(void *opaque,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d){
    (void)a;(void)b;(void)c;(void)d;return active(opaque)?0:1;
}
static bool exact_detail(vr_json_document *doc,const char *expected){
    const char *v=NULL;size_t n=0;
    return vr_json_root_is_object(doc)&&vr_json_object_key_count(doc,"detail")==1U&&
        vr_json_object_string(doc,"detail",&v,&n)&&n==strlen(expected)&&!memcmp(v,expected,n);
}
unsigned int vr_sau_delete_proxy_call(const vr_config *cfg,const char *id,int64_t deadline,
        const atomic_bool *cancel,const char **json){
    if(!json)return 500U;
    *json="{\"detail\":\"upstream temporarily unavailable\"}";
    unsigned int result=502U;
    call c={.deadline=deadline,.cancel=cancel};char credential[96]={0},url[128];
    CURL *easy=NULL;struct curl_slist *headers=NULL;vr_json_document *doc=NULL;vr_error error={0};
    if(!active(&c)||!vr_sau_delete_proxy_origin(cfg,&c.port)||!uuid(id)||
       !header(cfg->legacy_internal_secret,credential)||!vr_curl_runtime_init(&error))goto done;
    int k=snprintf(url,sizeof(url),"http://127.0.0.1:%u/accounts/%s",(unsigned)c.port,id);
    int64_t now=now_ms();if(k<0||(size_t)k>=sizeof(url)||now<0||now>=deadline)goto done;
    int64_t budget=deadline-now;long timeout=budget>30000LL?30000L:(long)budget;
    if(!(c.body=malloc(BODY_MAX))||!(easy=curl_easy_init())||!(headers=curl_slist_append(NULL,credential)))goto done;
    struct curl_slist *next=curl_slist_append(headers,"Content-Length: 0");if(!next)goto done;headers=next;
#define OPT(key,val) if(curl_easy_setopt(easy,key,val)!=CURLE_OK)goto done
    OPT(CURLOPT_URL,url);OPT(CURLOPT_HTTPHEADER,headers);OPT(CURLOPT_CUSTOMREQUEST,"DELETE");
    OPT(CURLOPT_PROTOCOLS_STR,"http");OPT(CURLOPT_REDIR_PROTOCOLS_STR,"http");
    OPT(CURLOPT_FOLLOWLOCATION,0L);OPT(CURLOPT_PROXY,"");OPT(CURLOPT_NOPROXY,"*");
    OPT(CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);OPT(CURLOPT_FRESH_CONNECT,1L);OPT(CURLOPT_FORBID_REUSE,1L);
    OPT(CURLOPT_NOSIGNAL,1L);OPT(CURLOPT_TIMEOUT_MS,timeout);OPT(CURLOPT_CONNECTTIMEOUT_MS,timeout);
    OPT(CURLOPT_OPENSOCKETFUNCTION,dial);OPT(CURLOPT_OPENSOCKETDATA,&c);
    OPT(CURLOPT_WRITEFUNCTION,collect);OPT(CURLOPT_WRITEDATA,&c);
    OPT(CURLOPT_NOPROGRESS,0L);OPT(CURLOPT_XFERINFOFUNCTION,progress);OPT(CURLOPT_XFERINFODATA,&c);
#undef OPT
    long status=0;
    if(!active(&c)||curl_easy_perform(easy)!=CURLE_OK||!active(&c)||
       curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&status)!=CURLE_OK||
       !vr_json_parse(c.body,c.n,BODY_MAX,&doc,&error))goto done;
    if(status==200L){
        bool ok=false;
        if(vr_json_root_is_object(doc)&&vr_json_value_size(doc,vr_json_root_value(doc))==1U&&
           vr_json_object_bool(doc,"ok",&ok)&&ok){
            *json="{\"ok\":true}";result=200U;
        }
    }else if(status==401L||status==403L){*json="{\"detail\":\"not authorized\"}";result=401U;}
    else if(status==404L&&exact_detail(doc,"resource not found: social account not found")){
        *json="{\"detail\":\"resource not found: resource not found: social account not found\"}";result=404U;
    }else if(status==409L&&exact_detail(doc,"conflict: account is busy; wait for browser login")){
        *json="{\"detail\":\"conflict: conflict: account is busy; wait for browser login\"}";result=409U;
    }else if(status==409L&&exact_detail(doc,"conflict: account is busy; wait for the current check or publish job")){
        *json="{\"detail\":\"conflict: conflict: account is busy; wait for the current check or publish job\"}";result=409U;
    }
done:
    vr_json_document_free(doc);if(c.body){vr_crypto_clear(c.body,c.n);free(c.body);}
    if(easy)curl_easy_cleanup(easy);
    if(headers&&headers->data)vr_crypto_clear(headers->data,strlen(headers->data));
    curl_slist_free_all(headers);vr_crypto_clear(credential,sizeof(credential));
    return result;
}
