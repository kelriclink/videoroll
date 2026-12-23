#define _POSIX_C_SOURCE 200809L
#include "videoroll/realtime_contract.h"
#include <libwebsockets.h>
#include <openssl/rand.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define OUT_CAP 16U
#define OUT_BYTES (256U*1024U)
typedef struct session session;
typedef struct {session *head;unsigned active;} context;
typedef struct {char *text;size_t length;int64_t queued;} outbound;
struct session {
    vr_realtime_state state;
    struct lws *wsi;session *next;
    outbound queue[OUT_CAP];size_t count,bytes;
    char input[VR_REALTIME_MESSAGE_LIMIT];size_t used;
    bool receiving,binary,checked,linked,login_sent,http_reply;
    unsigned close_code;
    const char *close_text;
    int64_t heartbeat,flush,resource,queue_poll,login_poll;
};
static volatile sig_atomic_t stopping;
static void stop_signal(int sig){(void)sig;stopping=1;}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000L;
}
static bool private_net(const char *parent,const char *expected){
    char actual[128];ssize_t n=readlink("/proc/self/ns/net",actual,sizeof(actual)-1U);
    if(n<=0)return false;
    actual[n]=0;if(!strcmp(actual,parent)||strcmp(actual,expected))return false;
    struct if_nameindex *ifs=if_nameindex();if(!ifs)return false;
    bool lo=false,other=false;
    for(struct if_nameindex *i=ifs;i->if_index;++i){if(!strcmp(i->if_name,"lo"))lo=true;else other=true;}
    if_freenameindex(ifs);return lo&&!other;
}
static bool random_id(char id[37]){
    unsigned char p[16];if(RAND_bytes(p,sizeof(p))!=1)return false;
    p[6]=(unsigned char)((p[6]&15U)|64U);p[8]=(unsigned char)((p[8]&63U)|128U);
    return snprintf(id,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        p[0],p[1],p[2],p[3],p[4],p[5],p[6],p[7],p[8],p[9],p[10],p[11],p[12],p[13],p[14],p[15])==36;
}
static bool utc(char out[32]){
    time_t t=time(NULL);struct tm tm;if(!gmtime_r(&t,&tm))return false;
    return strftime(out,32,"%Y-%m-%dT%H:%M:%SZ",&tm)>0;
}
static void close_later(session *s,unsigned code,const char *detail){
    if(!s->close_code){s->close_code=code;s->close_text=detail;}
    if(s->wsi)lws_callback_on_writable(s->wsi);
}
static bool enqueue(session *s,char *message){
    if(!message)return true;
    size_t n=strnlen(message,OUT_BYTES+1U);int64_t now=now_ms();
    if(s->close_code||now<0||s->count>=OUT_CAP||n>OUT_BYTES-s->bytes){
        free(message);close_later(s,1013U,"synthetic outgoing queue full");return false;
    }
    s->queue[s->count++]=(outbound){message,n,now};s->bytes+=n;
    lws_callback_on_writable(s->wsi);return true;
}
static void unlink_session(context *c,session *s){
    if(s->linked){
        session **p=&c->head;while(*p&&*p!=s)p=&(*p)->next;
        if(*p){*p=s->next;--c->active;}
    }
    for(size_t i=0;i<s->count;++i)free(s->queue[i].text);
    memset(s,0,sizeof(*s));
}
static int header(struct lws *wsi,enum lws_token_indexes token,char *out,size_t cap){
    int n=lws_hdr_total_length(wsi,token);
    if(n<=0||(size_t)n>=cap)return -1;
    char extra[2];
    if(lws_hdr_copy_fragment(wsi,extra,sizeof(extra),token,1)>=0||lws_hdr_fragment_length(wsi,token,1)>0)return -1;
    if(lws_hdr_copy(wsi,out,(int)cap,token)!=n||memchr(out,0,(size_t)n))return -1;
    return n;
}
static bool fixture_cookie(const char *raw,size_t n){
    /* Synthetic cookie only. Original admin cookie/DB/HMAC validation
     * is not replaced by this test-only comparison. */
    for(size_t i=0;i<n;++i){unsigned char c=(unsigned char)raw[i];if((c<32U&&c!='\t')||c>=127U)return false;}
    size_t start=0;
    while(start<n){
        size_t end=start;while(end<n&&raw[end]!=';')++end;
        size_t a=start,b=end;
        while(a<b&&(raw[a]==' '||raw[a]=='\t'))++a;
        while(b>a&&(raw[b-1U]==' '||raw[b-1U]=='\t'))--b;
        const char *eq=memchr(raw+a,'=',b-a);
        if(eq&&(size_t)(eq-(raw+a))==22U&&!memcmp(raw+a,"videoroll_admin_device",22U)){
            size_t v=(size_t)(eq-raw)+1U;while(v<b&&(raw[v]==' '||raw[v]=='\t'))++v;
            return b-v==14U&&!memcmp(raw+v,"synthetic-only",14U);
        }
        start=end+1U;
    }
    return false;
}
static void inspect_handshake(struct lws *wsi,session *s){
    char origin[4096],host[4096],cookie[4096];
    int o=header(wsi,WSI_TOKEN_ORIGIN,origin,sizeof(origin)),h=header(wsi,WSI_TOKEN_HOST,host,sizeof(host));
    s->checked=true;
    if(o<0||h<0||!vr_realtime_origin_allowed(origin,(size_t)o,host,(size_t)h)){
        s->close_code=4403U;s->close_text="authentication or origin rejected";return;
    }
    int n=header(wsi,WSI_TOKEN_HTTP_COOKIE,cookie,sizeof(cookie));
    if(n<0||!fixture_cookie(cookie,(size_t)n)){s->close_code=4401U;s->close_text="authentication or origin rejected";}
}
static bool snapshot(session *s,const char *topic,const char *data){
    char id[37],at[32],*out=NULL;
    if(!random_id(id)||!utc(at)||!vr_realtime_snapshot(topic,data,strlen(data),id,at,&out)){
        close_later(s,1011U,"synthetic event failure");return false;
    }
    return enqueue(s,out);
}
static void timed(session *s){
    int64_t now=now_ms();if(now<0){close_later(s,1011U,"synthetic clock failed");return;}
    if(s->close_code)return;
    if(s->count&&now-s->queue[0].queued>=5000LL){close_later(s,1013U,"synthetic send timeout");return;}
    char *out=NULL;
    if(now>=s->heartbeat){
        s->heartbeat=now+20000LL;
        if(!vr_realtime_heartbeat(&out)||!enqueue(s,out)){close_later(s,1011U,"heartbeat failed");return;}
    }
    if(s->state.dirty.count&&now>=s->flush){
        s->flush=now+800LL;out=NULL;
        if(!vr_realtime_flush(&s->state,&out)||!enqueue(s,out)){close_later(s,1011U,"flush failed");return;}
    }
    if(vr_realtime_has_topic(&s->state.subscribed,"resources")&&now>=s->resource){
        s->resource=now+3000LL;if(!snapshot(s,"resources","{\"cpu\":{\"cores\":2},\"synthetic\":true}"))return;
    }
    if(vr_realtime_has_topic(&s->state.subscribed,"queue")&&now>=s->queue_poll){
        s->queue_poll=now+20000LL;if(!snapshot(s,"queue","{\"queues\":[{\"name\":\"synthetic\",\"ready\":2}]}"))return;
    }
    if(vr_realtime_has_topic(&s->state.subscribed,"publishing")&&now>=s->login_poll){
        s->login_poll=now+2000LL;
        if(!s->login_sent){
            if(!snapshot(s,"publishing","{\"id\":\"00000000-0000-4000-8000-000000000002\",\"platform\":\"douyin\",\"status\":\"synthetic\"}"))return;
            s->login_sent=true;
        }
    }
    lws_set_timer_usecs(s->wsi,100000U);
}
static void notify_all(context *c,bool gap,unsigned repeats){
    static const char raw[]="{\"topics\":[\"tasks\",\"task:00000000-0000-4000-8000-000000000003\"],\"kind\":\"task.deleted\",\"entity_id\":\"00000000-0000-4000-8000-000000000003\"}";
    for(session *s=c->head;s;s=s->next){
        if(s->close_code)continue;
        if(gap){vr_realtime_gap(&s->state);continue;}
        for(unsigned i=0;i<repeats;++i){
            char id[37],at[32],*out=NULL;
            if(!random_id(id)||!utc(at)||!vr_realtime_notification(&s->state,raw,sizeof(raw)-1U,id,at,&out)){
                close_later(s,1011U,"synthetic notify failed");break;
            }
            if(!enqueue(s,out))break;
        }
    }
}
static int http_reply(struct lws *wsi,session *s,unsigned status){
    unsigned char h[LWS_PRE+512U],*p=h+LWS_PRE,*end=h+sizeof(h);
    static const char body[]="{\"status\":\"synthetic-only\"}";
    s->http_reply=true;
    if(lws_add_http_header_status(wsi,status,&p,end)||
       lws_add_http_header_content_length(wsi,sizeof(body)-1U,&p,end)||
       lws_add_http_header_by_token(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,(const unsigned char*)"application/json",16,&p,end)||
       lws_add_http_header_by_name(wsi,(const unsigned char*)"connection:",(const unsigned char*)"close",5,&p,end)||
       lws_finalize_write_http_header(wsi,h+LWS_PRE,&p,end))return -1;
    return lws_callback_on_writable(wsi)<0?-1:0;
}
static int callback(struct lws *wsi,enum lws_callback_reasons reason,void *user,void *in,size_t len){
    session *s=user;context *c=lws_context_user(lws_get_context(wsi));
    switch(reason){
    case LWS_CALLBACK_HTTP:{
        if(!s||!in||len>128U)return -1;
        char *uri=NULL;int n_uri=0;int method=lws_http_get_uri_and_method(wsi,&uri,&n_uri);
        if(method!=LWSHUMETH_GET||!uri||n_uri<=0||n_uri>128||memchr(uri,0,(size_t)n_uri))return http_reply(wsi,s,405U);
        char path[129];memcpy(path,uri,(size_t)n_uri);path[n_uri]=0;
        if(!strcmp(path,"/health"))return http_reply(wsi,s,200U);
        static const char key[]="x-vr-fixture-token:";char token[32];int n=lws_hdr_custom_length(wsi,key,(int)strlen(key));
        if(n!=14||lws_hdr_custom_copy(wsi,token,sizeof(token),key,(int)strlen(key))!=n||memchr(token,0,(size_t)n)||memcmp(token,"synthetic-only",14U))
            return http_reply(wsi,s,403U);
        if(!strcmp(path,"/fixture/notify"))notify_all(c,false,1);
        else if(!strcmp(path,"/fixture/gap"))notify_all(c,true,1);
        else if(!strcmp(path,"/fixture/burst"))notify_all(c,false,32);
        else return http_reply(wsi,s,404U);
        return http_reply(wsi,s,200U);
    }
    case LWS_CALLBACK_HTTP_WRITEABLE:{
        if(!s||!s->http_reply)return -1;
        static const char body[]="{\"status\":\"synthetic-only\"}";
        unsigned char bytes[LWS_PRE+sizeof(body)-1U];memcpy(bytes+LWS_PRE,body,sizeof(body)-1U);
        (void)lws_write(wsi,bytes+LWS_PRE,sizeof(body)-1U,LWS_WRITE_HTTP_FINAL);return -1;
    }
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION:{
        if(!s)return -1;
        char path[128];int n=lws_hdr_copy(wsi,path,sizeof(path),WSI_TOKEN_GET_URI);
        if(n!=10||memcmp(path,"/ws/events",10U))return 1;
        inspect_handshake(wsi,s);return 0;
    }
    case LWS_CALLBACK_ESTABLISHED:{
        if(!s)return -1;
        s->wsi=wsi;
        if(!s->checked){s->close_code=4403U;s->close_text="authentication or origin rejected";}
        if(s->close_code){lws_callback_on_writable(wsi);return 0;}
        if(c->active>=8U){close_later(s,1013U,"synthetic connections busy");return 0;}
        s->linked=true;s->next=c->head;c->head=s;++c->active;
        int64_t now=now_ms();char id[37],*out=NULL;
        if(now<0||!random_id(id)||!vr_realtime_ready(id,&out)||!enqueue(s,out)){close_later(s,1011U,"ready failed");return 0;}
        s->heartbeat=now+20000LL;s->resource=now+3000LL;s->flush=s->queue_poll=s->login_poll=now;
        lws_set_timer_usecs(wsi,100000U);return 0;
    }
    case LWS_CALLBACK_RECEIVE:{
        if(!s||s->close_code)return 0;
        if(!s->receiving){s->receiving=true;s->binary=lws_frame_is_binary(wsi)!=0;s->used=0;}
        if(!s->binary){
            if(len>VR_REALTIME_MESSAGE_LIMIT-s->used){close_later(s,1009U,"message too large");return 0;}
            if(len)memcpy(s->input+s->used,in,len);
            s->used+=len;
        }
        if(lws_is_final_fragment(wsi)&&lws_remaining_packet_payload(wsi)==0U){
            if(!s->binary){
                char *out=NULL;unsigned code=0;bool clear_login=false;
                if(!vr_realtime_client(&s->state,s->input,s->used,&out,&code,&clear_login)){close_later(s,1011U,"synthetic client error");return 0;}
                if(clear_login)s->login_sent=false;
                if(code){free(out);close_later(s,code,"message too large");return 0;}
                (void)enqueue(s,out);
            }
            s->receiving=false;s->used=0;
        }
        return 0;
    }
    case LWS_CALLBACK_SERVER_WRITEABLE:{
        if(!s)return -1;
        if(s->close_code){
            lws_close_reason(wsi,(enum lws_close_status)s->close_code,(unsigned char*)s->close_text,strlen(s->close_text));return -1;
        }
        if(!s->count)return 0;
        outbound o=s->queue[0];unsigned char *bytes=malloc(LWS_PRE+o.length);
        if(!bytes)return -1;
        memcpy(bytes+LWS_PRE,o.text,o.length);
        int n=lws_write(wsi,bytes+LWS_PRE,o.length,LWS_WRITE_TEXT);free(bytes);
        if(n<0||(size_t)n!=o.length)return -1;
        free(o.text);s->bytes-=o.length;--s->count;
        memmove(s->queue,s->queue+1U,s->count*sizeof(s->queue[0]));
        if(s->count)lws_callback_on_writable(wsi);
        return 0;
    }
    case LWS_CALLBACK_TIMER:if(s&&s->linked)timed(s);return 0;
    case LWS_CALLBACK_CLOSED:if(s)unlink_session(c,s);return 0;
    default:return lws_callback_http_dummy(wsi,reason,user,in,len);
    }
}
int main(int argc,char **argv){
    if(argc!=4||strcmp(argv[1],"--fixture-only")||!private_net(argv[2],argv[3]))return 2;
    static const struct lws_protocols protocols[]={{"http",callback,sizeof(session),4096U,0,NULL,0},{NULL,NULL,0,0,0,NULL,0}};
    context c={0};struct lws_context_creation_info info={0};
    info.port=18300;info.iface="127.0.0.1";info.protocols=protocols;info.user=&c;
    info.uid=(uid_t)-1;info.gid=(gid_t)-1;info.options=LWS_SERVER_OPTION_VALIDATE_UTF8;
    struct sigaction sa={0};sa.sa_handler=stop_signal;sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM,&sa,NULL);sigaction(SIGINT,&sa,NULL);
    lws_set_log_level(LLL_ERR|LLL_WARN,NULL);struct lws_context *ctx=lws_create_context(&info);if(!ctx)return 2;
    int rc=0;while(!stopping){if(lws_service(ctx,50)<0){rc=2;break;}}
    lws_context_destroy(ctx);return c.active?2:rc;
}
