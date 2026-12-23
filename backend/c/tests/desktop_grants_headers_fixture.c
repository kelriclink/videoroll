/* Debug test-only LWS header admission probe. No grant issuance, lookup,
 * authorization decision, DB access, proxy identity, or production routing. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/desktop_grants_policy.h"
#include "videoroll/auth.h"
#include "videoroll/crypto.h"
#include <libwebsockets.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#define FIXTURE_SECRET "desktop-grant-test-only-secret"
#define FIXTURE_PASSWORD "isolated-synthetic-password-hash"
#define CAP 8193U
static volatile sig_atomic_t stop;
static void ending(int sig){(void)sig;stop=1;}
static bool raw_value(const char *s,size_t n){
    for(size_t i=0;i<n;i++){unsigned char ch=(unsigned char)s[i];if((ch<32U&&ch!='\t')||ch==127U)return false;}
    return s[n]=='\0';
}
static bool cookie_canonical_verify(vr_desktop_span cookie){
    /* Rust signs parsed i64 in canonical decimal form; preserve raw cookie
     * independently for eventual fingerprint. No changes to common auth. */
    const char *first=memchr(cookie.data,'.',cookie.length);
    if(!first||first==cookie.data)return false;
    const char *last=memchr(first+1,'.',cookie.length-(size_t)(first+1-cookie.data));
    if(!last||last==first+1)return false;
    const char *p=first+1;if(*p=='+'||*p=='-'){if(*p=='-')return false;p++;}
    if(p==last)return false;
    int64_t expires=0;
    while(p<last){if(*p<'0'||*p>'9')return false;int digit=*p++-'0';if(expires>(INT64_MAX-digit)/10)return false;expires=expires*10+digit;}
    const size_t tail=cookie.length-(size_t)(last-cookie.data);
    if(tail!=44U)return false;
    char canon[2072];
    int n=snprintf(canon,sizeof(canon),"videoroll_admin_device=%.*s.%lld%.*s",(int)(first-cookie.data),cookie.data,(long long)expires,(int)tail,last);
    bool ok=n>0&&(size_t)n<sizeof(canon)&&vr_auth_admin_cookie_valid(FIXTURE_SECRET,FIXTURE_PASSWORD,canon);
    vr_crypto_clear(canon,sizeof(canon));return ok;
}
static bool cookies(struct lws *wsi){
    const enum lws_token_indexes token=WSI_TOKEN_HTTP_COOKIE;
    char aggregate[CAP],fields[CAP];vr_desktop_span headers[128],selected;
    bool ok=false;
    int total=lws_hdr_total_length(wsi,token);
    if(total<=0||(size_t)total>=CAP)goto done;
    memset(aggregate,0xff,sizeof(aggregate));
    if(lws_hdr_copy(wsi,aggregate,(int)sizeof(aggregate),token)!=total||!raw_value(aggregate,(size_t)total))goto done;
    size_t offset=0,n=0;
    for(int frag=0;frag<=128;frag++){
        int len=lws_hdr_fragment_length(wsi,token,frag);
        if(len<0||(size_t)len>=sizeof(fields)-offset)goto done;
        memset(fields+offset,0xff,sizeof(fields)-offset);
        int copied=lws_hdr_copy_fragment(wsi,fields+offset,(int)(sizeof(fields)-offset),token,frag);
        if(copied<0){if(len==0)break;goto done;}
        if(n>=128||copied!=len||!raw_value(fields+offset,(size_t)len))goto done;
        headers[n++]=(vr_desktop_span){fields+offset,(size_t)len};offset+=(size_t)len+1U;
    }
    ok=vr_desktop_cookie_extract(headers,n,&selected)&&selected.length>0&&cookie_canonical_verify(selected);
done:
    vr_crypto_clear(aggregate,sizeof(aggregate));vr_crypto_clear(fields,sizeof(fields));return ok;
}
static const char *const names[]={"x-original-uri:","x-desktop-grant:","x-desktop-resource:"};
struct counters{unsigned n[3];};
static void count_headers(const char *name,int nlen,void *opaque){
    struct counters *c=opaque;
    if(nlen<0)return;
    for(size_t i=0;i<3;i++)if((size_t)nlen==strlen(names[i])&&!strncasecmp(name,names[i],(size_t)nlen))c->n[i]++;
}
static bool custom(struct lws *wsi,size_t i,char buf[CAP],vr_desktop_span *out,unsigned count){
    *out=(vr_desktop_span){0};
    int len=lws_hdr_custom_length(wsi,names[i],(int)strlen(names[i]));
    if(count>1)return false;
    if(len<0)return count==0;
    if(count!=1||(size_t)len>=CAP)return false;
    memset(buf,0xff,CAP);
    if(lws_hdr_custom_copy(wsi,buf,(int)CAP,names[i],(int)strlen(names[i]))!=len||!raw_value(buf,(size_t)len))return false;
    *out=(vr_desktop_span){buf,(size_t)len};return true;
}
static unsigned validate(struct lws *wsi){
    if(!cookies(wsi))return 401;
    struct counters count={{0}};char buffers[3][CAP];vr_desktop_span values[3];vr_desktop_scope scope;
    unsigned status=403;
    if(lws_hdr_custom_name_foreach(wsi,count_headers,&count))goto done;
    for(size_t i=0;i<3;i++)if(!custom(wsi,i,buffers[i],&values[i],count.n[i]))goto done;
    if(vr_desktop_scope_parse(values[0],values[1],values[2],&scope)==VR_DESKTOP_OK)status=204;
done:
    vr_crypto_clear(buffers,sizeof(buffers));vr_crypto_clear(&scope,sizeof(scope));return status;
}
static int callback(struct lws *wsi,enum lws_callback_reasons reason,void *user,void *in,size_t len){
    (void)user;
    if(reason!=LWS_CALLBACK_HTTP)return 0;
    unsigned status=404;
    /* Success only means parsed fixture headers, never an authorization. */
    if((len==13U&&!memcmp(in,"/fixture/root",13U))||(len==12U&&!memcmp(in,"/fixture/api",12U)))status=validate(wsi);
    unsigned char buf[LWS_PRE+512U],*p=buf+LWS_PRE,*end=buf+sizeof(buf);
    if(lws_add_http_header_status(wsi,status,&p,end)||lws_add_http_header_content_length(wsi,0,&p,end)||
        lws_finalize_write_http_header(wsi,buf+LWS_PRE,&p,end))return -1;
    return lws_http_transaction_completed(wsi)?-1:0;
}
int main(int argc,char **argv){
    if(argc!=2)return 2;
    char *end=NULL;long port=strtol(argv[1],&end,10);
    if(!end||*end||port<1024||port>65535)return 2;
    static const struct lws_protocols protocols[]={{"http",callback,0,0,0,NULL,0},{0}};
    struct lws_context_creation_info info={0};
    info.port=(int)port;info.iface="127.0.0.1";info.protocols=protocols;
    info.max_http_header_data=32768;info.max_http_header_pool=4;
    info.uid=(uid_t)-1;info.gid=(gid_t)-1;
    signal(SIGTERM,ending);signal(SIGINT,ending);
    lws_set_log_level(LLL_ERR|LLL_WARN,NULL);
    struct lws_context *context=lws_create_context(&info);if(!context)return 2;
    while(!stop&&lws_service(context,100)>=0){}
    lws_context_destroy(context);return 0;
}
