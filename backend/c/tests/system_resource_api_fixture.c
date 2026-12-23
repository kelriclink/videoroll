#define _POSIX_C_SOURCE 200809L
#include "system_resource_fixture.h"
#include <libwebsockets.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RESPONSE_CAP (8U*1024U*1024U)
typedef struct {
    vr_resource_test_fixture *fixture;
    vr_resource_cache *cache;
    const char *key;
} context;
typedef struct {
    vr_resource_cache_job *job;
    char *response;
    size_t length,offset;
    bool event;
} session;
static volatile sig_atomic_t stopping;
static void stop_signal(int sig){(void)sig;stopping=1;}
static void reset(session *s){
    if(s->job)vr_resource_cache_job_free(s->job);
    free(s->response);*s=(session){0};
}
static int reply(struct lws *wsi,session *s,unsigned int status,const char *body){
    size_t length=strnlen(body,RESPONSE_CAP+1U);
    if(length>RESPONSE_CAP)return -1;
    free(s->response);s->response=strdup(body);if(!s->response)return -1;
    s->length=length;s->offset=0;
    unsigned char header[LWS_PRE+512U],*p=header+LWS_PRE,*end=header+sizeof(header);
    if(lws_add_http_common_headers(wsi,status,"application/json",(lws_filepos_t)length,&p,end)||
       lws_finalize_write_http_header(wsi,header+LWS_PRE,&p,end))return -1;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,10);
    return lws_callback_on_writable(wsi)<0?-1:0;
}
static int write_body(struct lws *wsi,session *s){
    if(!s->response)return 0;
    unsigned char buf[LWS_PRE+16384U];
    size_t remaining=s->length-s->offset,n=remaining>16384U?16384U:remaining;
    memcpy(buf+LWS_PRE,s->response+s->offset,n);
    enum lws_write_protocol type=n==remaining?LWS_WRITE_HTTP_FINAL:LWS_WRITE_HTTP;
    int written=lws_write(wsi,buf+LWS_PRE,n,type);
    if(written<0||(size_t)written!=n)return -1;
    s->offset+=n;
    if(type==LWS_WRITE_HTTP_FINAL){reset(s);return lws_http_transaction_completed(wsi)?-1:0;}
    return lws_callback_on_writable(wsi)<0?-1:0;
}
static bool token(struct lws *wsi){
    static const char header[]="x-vr-fixture-token:",expected[]="synthetic-only";
    int n=lws_hdr_custom_length(wsi,header,(int)strlen(header));char raw[sizeof(expected)];
    if(n!=(int)sizeof(expected)-1)return false;
    return lws_hdr_custom_copy(wsi,raw,(int)sizeof(raw),header,(int)strlen(header))==n&&
        !memchr(raw,0,(size_t)n)&&!memcmp(raw,expected,(size_t)n);
}
static int callback(struct lws *wsi,enum lws_callback_reasons reason,void *user,void *in,size_t len){
    session *s=user;context *c=lws_context_user(lws_get_context(wsi));
    switch(reason){
    case LWS_CALLBACK_HTTP:{
        if(!s||!in||len>256U)return -1;
        reset(s);
        char *uri=NULL;int n=0,method=lws_http_get_uri_and_method(wsi,&uri,&n);
        if(!uri||n<=0||n>256||memchr(uri,0,(size_t)n))return -1;
        char path[257];memcpy(path,uri,(size_t)n);path[n]=0;
        if(method!=LWSHUMETH_GET)return reply(wsi,s,405U,"{\"detail\":\"fixture GET only\"}");
        if(!strcmp(path,"/health"))return reply(wsi,s,200U,"{\"status\":\"synthetic-only\"}");
        s->event=!strcmp(path,"/fixture/resource-event");
        if(!s->event&&strcmp(path,"/api/v1/system/resources"))return reply(wsi,s,404U,"{\"detail\":\"fixture route not found\"}");
        if(!token(wsi))return reply(wsi,s,401U,"{\"detail\":\"synthetic fixture token required\"}");
        vr_resource_cache_state state;
        s->job=vr_resource_cache_submit(c->cache,c->key,10000U,&state);
        if(!s->job)return reply(wsi,s,503U,"{\"detail\":\"synthetic resource worker busy\"}");
        lws_set_timeout(wsi,PENDING_TIMEOUT_USER_OK,12);
        lws_set_timer_usecs(wsi,10000U);return 0;
    }
    case LWS_CALLBACK_TIMER:{
        if(!s||!s->job)return 0;
        vr_resource_snapshot_token result;
        vr_resource_cache_state state=vr_resource_cache_poll(s->job,vr_resource_test_fixture_clock(c->fixture),&result);
        if(state==VR_RESOURCE_PENDING){lws_set_timer_usecs(wsi,10000U);return 0;}
        vr_resource_cache_job_free(s->job);s->job=NULL;
        if(state!=VR_RESOURCE_OK)return reply(wsi,s,503U,"{\"detail\":\"synthetic sampling unavailable\"}");
        const char *body=vr_resource_test_fixture_body(c->fixture,result.token);
        if(!body)return reply(wsi,s,500U,"{\"detail\":\"synthetic result unavailable\"}");
        if(!s->event)return reply(wsi,s,200U,body);
        char *event=NULL;
        if(!vr_resource_envelope_event(body,"00000000-0000-4000-8000-000000000001",&event))return -1;
        int rc=reply(wsi,s,200U,event);free(event);return rc;
    }
    case LWS_CALLBACK_HTTP_WRITEABLE:return s?write_body(wsi,s):-1;
    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:
    case LWS_CALLBACK_CLOSED_HTTP:
        if(s)reset(s);
        return 0;
    default:return lws_callback_http_dummy(wsi,reason,user,in,len);
    }
}
/* Never bind a host network. Test harness also verifies namespace IDs differ
 * from host, brings up private loopback, and installs synthetic mounts. */
static bool private_loopback(const char *ns){
    char current[128];ssize_t n=readlink("/proc/self/ns/net",current,sizeof(current)-1U);
    if(n<=0||!ns)return false;
    current[n]=0;if(strcmp(current,ns))return false;
    struct if_nameindex *ifaces=if_nameindex();if(!ifaces)return false;
    bool lo=false,other=false;
    for(struct if_nameindex *it=ifaces;it->if_index;++it){if(!strcmp(it->if_name,"lo"))lo=true;else other=true;}
    if_freenameindex(ifaces);return lo&&!other;
}
int main(int argc,char **argv){
    if(argc!=8||!private_loopback(argv[6]))return 2;
    long port=strtol(argv[7],NULL,10);
    if(port<1024||port>65535||port==18080||port==18087)return 2;
    context c={0};
    c.fixture=vr_resource_test_fixture_new(argv[1],argv[2],argv[3],strtoull(argv[5],NULL,10),true);
    if(!c.fixture)return 2;
    c.key=strcmp(argv[4],"N")?argv[4]+1:NULL;
    c.cache=vr_resource_test_fixture_cache(c.fixture,4U);
    if(!c.cache){vr_resource_test_fixture_free(c.fixture);return 2;}
    static const struct lws_protocols protocols[]={{"http",callback,sizeof(session),0,0,NULL,0},{NULL,NULL,0,0,0,NULL,0}};
    struct lws_context_creation_info info={0};
    info.port=(int)port;info.iface="127.0.0.1";info.protocols=protocols;info.user=&c;
    info.gid=(gid_t)-1;info.uid=(uid_t)-1;
    struct sigaction sa={0};sa.sa_handler=stop_signal;sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM,&sa,NULL);sigaction(SIGINT,&sa,NULL);
    lws_set_log_level(LLL_ERR|LLL_WARN,NULL);
    struct lws_context *ctx=lws_create_context(&info);
    int rc=0;
    if(!ctx)rc=2;
    else{
        while(!stopping){if(lws_service(ctx,50)<0){rc=2;break;}}
        lws_context_destroy(ctx);
    }
    vr_resource_cache_stop(c.cache);
    if(!vr_resource_cache_wait_stopped(c.cache,10000U)||!vr_resource_cache_destroy(c.cache))return 2;
    vr_resource_test_fixture_free(c.fixture);return rc;
}
