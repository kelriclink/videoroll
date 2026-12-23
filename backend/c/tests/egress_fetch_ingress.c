#define _POSIX_C_SOURCE 200809L
#include "egress_fetch_fixture.h"
#include "yyjson.h"
#include <curl/curl.h>
#include <libwebsockets.h>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#define BODY_CAP 32768U
#define RESPONSE_CAP (4U*1024U*1024U)
#define WORKER_CAP 4U
#define BODY_SLOTS 8U
typedef struct {atomic_uint active;unsigned body_slots;char expected[68];} context;
typedef struct {
    atomic_uint refs;
    atomic_bool cancel,done;
    context *owner;
    char *body,*result;
    size_t used;
} job;
typedef struct {
    char *body,*response;
    size_t used,length,offset,expected_body;
    int64_t body_deadline;
    bool waiting,close_after;
    job *work;
    context *body_owner; /* event-loop owned admission slot */
} session;
static volatile sig_atomic_t stop;
static void stop_signal(int sig){(void)sig;stop=1;}
static int64_t monotonic_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000L;
}
static void pause_ms(unsigned ms){
    struct timespec t={.tv_sec=ms/1000U,.tv_nsec=(long)(ms%1000U)*1000000L};(void)nanosleep(&t,NULL);
}
static void job_release(job *w){
    if(w&&atomic_fetch_sub_explicit(&w->refs,1U,memory_order_acq_rel)==1U){free(w->body);free(w->result);free(w);}
}
static void *run(void *arg){
    job *w=arg;context *c=w->owner;
    w->result=vr_egress_fixture_http(w->body,w->used,&w->cancel);
    atomic_store_explicit(&w->done,true,memory_order_release);
    job_release(w);
    /* No access to job or context after active decrement. */
    atomic_fetch_sub_explicit(&c->active,1U,memory_order_release);
    return NULL;
}
static void release_body_slot(session *s){
    if(s->body_owner){--s->body_owner->body_slots;s->body_owner=NULL;}
}
static void reset(session *s){
    release_body_slot(s);
    if(s->work){atomic_store(&s->work->cancel,true);job_release(s->work);}
    free(s->body);free(s->response);*s=(session){0};
}
static int header_only(struct lws *wsi,unsigned status,size_t length,const char *type,const char *allow){
    bool close_after=status>=400U;
    unsigned char h[LWS_PRE+512U],*p=h+LWS_PRE,*end=h+sizeof(h);
    if(lws_add_http_header_status(wsi,status,&p,end)||
       lws_add_http_header_content_length(wsi,(lws_filepos_t)length,&p,end)||
       (type&&lws_add_http_header_by_token(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,(const unsigned char*)type,(int)strlen(type),&p,end))||
       (allow&&lws_add_http_header_by_name(wsi,(const unsigned char*)"allow:",(const unsigned char*)allow,(int)strlen(allow),&p,end))||
       (close_after&&lws_add_http_header_by_name(wsi,(const unsigned char*)"connection:",(const unsigned char*)"close",5,&p,end))||
       lws_finalize_write_http_header(wsi,h+LWS_PRE,&p,end))return -1;
    return close_after||lws_http_transaction_completed(wsi)?-1:0;
}
static int reply(struct lws *wsi,session *s,unsigned status,const char *body){
    if(s->response)return -1;
    size_t n=strnlen(body,RESPONSE_CAP+1U);if(n>RESPONSE_CAP)return -1;
    s->response=strdup(body);if(!s->response)return -1;
    s->length=n;s->waiting=false;
    release_body_slot(s);free(s->body);s->body=NULL;
    lws_set_timer_usecs(wsi,LWS_SET_TIMER_USEC_CANCEL);
    unsigned char h[LWS_PRE+512U],*p=h+LWS_PRE,*end=h+sizeof(h);
    if(lws_add_http_header_status(wsi,status,&p,end)||
       lws_add_http_header_content_length(wsi,(lws_filepos_t)n,&p,end)||
       lws_add_http_header_by_token(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,(const unsigned char*)"application/json",16,&p,end)||
       (s->close_after&&lws_add_http_header_by_name(wsi,(const unsigned char*)"connection:",(const unsigned char*)"close",5,&p,end))||
       lws_finalize_write_http_header(wsi,h+LWS_PRE,&p,end))return -1;
    lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,10);
    return lws_callback_on_writable(wsi)<0?-1:0;
}
static int write_body(struct lws *wsi,session *s){
    if(!s->response)return 0;
    unsigned char buffer[LWS_PRE+16384U];size_t left=s->length-s->offset,n=left>16384U?16384U:left;
    memcpy(buffer+LWS_PRE,s->response+s->offset,n);
    enum lws_write_protocol type=n==left?LWS_WRITE_HTTP_FINAL:LWS_WRITE_HTTP;
    int wrote=lws_write(wsi,buffer+LWS_PRE,n,type);
    if(wrote<0||(size_t)wrote!=n)return -1;
    s->offset+=n;
    if(type==LWS_WRITE_HTTP_FINAL){
        bool close_after=s->close_after;reset(s);
        return close_after||lws_http_transaction_completed(wsi)?-1:0;
    }
    return lws_callback_on_writable(wsi)<0?-1:0;
}
static void count_auth_name(const char *name,int n,void *arg){
    static const char token[]="x-videoroll-internal-token:";
    unsigned *count=arg;
    if(n==(int)sizeof(token)-1&&!strncasecmp(name,token,sizeof(token)-1U))++*count;
}
static unsigned auth(struct lws *wsi,const context *c){
    static const char header[]="x-videoroll-internal-token:";
    int n=lws_hdr_custom_length(wsi,header,(int)(sizeof(header)-1U));
    unsigned count=0;
    if(lws_hdr_custom_name_foreach(wsi,count_auth_name,&count))return 403U;
    if(n<0)return count?403U:401U;
    if(count!=1U)return 403U; /* fail closed on later uninspectable value */
    char raw[4096]={0};bool valid=false;
    if(n>0&&(size_t)n<sizeof(raw)&&lws_hdr_custom_copy(wsi,raw,(int)sizeof(raw),header,(int)(sizeof(header)-1U))==n&&
       !memchr(raw,0,(size_t)n)){
        const char *p=raw;size_t len=(size_t)n;
        while(len&&(*p==' '||*p=='\t')){++p;--len;}
        while(len&&(p[len-1U]==' '||p[len-1U]=='\t'))--len;
        valid=len==67U&&CRYPTO_memcmp(p,c->expected,67U)==0;
    }
    OPENSSL_cleanse(raw,sizeof(raw));return valid?200U:403U;
}
static bool make_token(char token[68]){
    static const char secret[]="isolated-egress-secret-with-no-production-access";
    static const unsigned char scope[]="videoroll-internal-service:v1";
    static const char hex[]="0123456789abcdef";
    unsigned char digest[EVP_MAX_MD_SIZE];unsigned int n=0;
    if(!HMAC(EVP_sha256(),secret,(int)(sizeof(secret)-1U),scope,sizeof(scope)-1U,digest,&n)||n!=32U)return false;
    memcpy(token,"v1.",3U);
    for(size_t i=0;i<32U;++i){token[3U+i*2U]=hex[digest[i]>>4U];token[4U+i*2U]=hex[digest[i]&15U];}
    token[67]=0;OPENSSL_cleanse(digest,sizeof(digest));return true;
}
static int start_worker(struct lws *wsi,session *s,context *c){
    s->waiting=false;release_body_slot(s);
    lws_set_timer_usecs(wsi,LWS_SET_TIMER_USEC_CANCEL);
    if(atomic_load_explicit(&c->active,memory_order_acquire)>=WORKER_CAP)
        return reply(wsi,s,503U,"{\"detail\":\"synthetic fixture worker busy\"}");
    job *w=calloc(1,sizeof(*w));if(!w)return -1;
    atomic_init(&w->refs,2U);atomic_init(&w->cancel,false);atomic_init(&w->done,false);
    w->owner=c;w->body=s->body;w->used=s->used;s->body=NULL;
    atomic_fetch_add(&c->active,1U);
    pthread_t tid;pthread_attr_t attr;
    if(pthread_attr_init(&attr)!=0){atomic_fetch_sub(&c->active,1U);job_release(w);job_release(w);return -1;}
    int rc=pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
    if(!rc)rc=pthread_create(&tid,&attr,run,w);
    pthread_attr_destroy(&attr);
    if(rc){atomic_fetch_sub(&c->active,1U);job_release(w);job_release(w);return -1;}
    s->work=w;
    lws_set_timeout(wsi,PENDING_TIMEOUT_USER_OK,65);
    lws_set_timer_usecs(wsi,10000U);return 0;
}
static int finish_worker(struct lws *wsi,session *s){
    job *w=s->work;
    if(!atomic_load_explicit(&w->done,memory_order_acquire)){lws_set_timer_usecs(wsi,10000U);return 0;}
    yyjson_doc *d=w->result?yyjson_read(w->result,strlen(w->result),0):NULL;
    yyjson_val *root=d?yyjson_doc_get_root(d):NULL;
    unsigned status=(unsigned)yyjson_get_uint(yyjson_obj_get(root,"status"));
    char *body=NULL;
    if(status==200U)body=yyjson_val_write(yyjson_obj_get(root,"response"),0,NULL);
    else if(status>=400U&&status<=599U){
        const char *detail=yyjson_get_str(yyjson_obj_get(root,"detail"));
        yyjson_mut_doc *m=yyjson_mut_doc_new(NULL);yyjson_mut_val *r=m?yyjson_mut_obj(m):NULL;
        if(r&&detail){yyjson_mut_doc_set_root(m,r);if(yyjson_mut_obj_add_str(m,r,"detail",detail))body=yyjson_mut_write(m,0,NULL);}
        yyjson_mut_doc_free(m);
    }
    yyjson_doc_free(d);s->work=NULL;job_release(w);
    int rc=body?reply(wsi,s,status,body):reply(wsi,s,502U,"{\"detail\":\"egress fetch failed\"}");
    free(body);return rc;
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
        if(!strcmp(path,"/health")){
            if(method==LWSHUMETH_GET)return reply(wsi,s,200U,"{\"status\":\"ok\"}");
            if(method==LWSHUMETH_HEAD)return header_only(wsi,200U,15U,"application/json",NULL);
            return header_only(wsi,405U,0U,NULL,"GET,HEAD");
        }
        if(strcmp(path,"/fetch"))return header_only(wsi,404U,0U,NULL,NULL);
        if(method!=LWSHUMETH_POST)return header_only(wsi,405U,0U,NULL,"POST");
        s->close_after=true; /* never dispatch pipelined bytes after fetch */
        unsigned check=auth(wsi,c);
        if(check!=200U){
            s->close_after=true;
            return reply(wsi,s,check,check==401U?"{\"detail\":\"internal service credentials required\"}":
                                                 "{\"detail\":\"invalid internal service credentials\"}");
        }
        int cl=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH);
        int te=lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING);
        /* A later CL fragment is ambiguous even if parser aggregates it. */
        char fragment[32];
        if(lws_hdr_copy_fragment(wsi,fragment,(int)sizeof(fragment),WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>=0||
           lws_hdr_fragment_length(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,1)>0)
            return reply(wsi,s,400U,"{\"detail\":\"ambiguous request body framing\"}");
        /* Installed LWS does not deliver a complete decoded chunked
         * request to this callback: fail closed, no synthetic dial.
         * Original axum supports chunked; this is a cutover blocker. */
        if(te>0){
            s->close_after=true;return reply(wsi,s,501U,"{\"detail\":\"fixture transfer-encoding is unsupported\"}");
        }
        size_t length=0U;
        if(cl>0){
            char text[32];if(cl>=(int)sizeof(text)||lws_hdr_copy(wsi,text,(int)sizeof(text),WSI_TOKEN_HTTP_CONTENT_LENGTH)!=cl)return -1;
            for(int i=0;i<cl;++i){
                if(text[i]<'0'||text[i]>'9')return -1;
                if(length>BODY_CAP)break;
                length=length*10U+(size_t)(text[i]-'0');
            }
        }
        if(length>BODY_CAP){
            s->close_after=true;return reply(wsi,s,413U,"{\"detail\":\"egress request body is too large\"}");
        }
        if(!length&&te<=0)return reply(wsi,s,422U,"{\"detail\":\"invalid egress request JSON\"}");
        if(c->body_slots>=BODY_SLOTS){
            s->close_after=true;return reply(wsi,s,503U,"{\"detail\":\"synthetic fixture body admission busy\"}");
        }
        s->body=malloc(BODY_CAP);if(!s->body)return -1;
        ++c->body_slots;s->body_owner=c;
        s->expected_body=length;
        int64_t start=monotonic_ms();if(start<0)return -1;
        s->body_deadline=start+10000LL;s->waiting=true;
        lws_set_timeout(wsi,PENDING_TIMEOUT_HTTP_CONTENT,12);
        lws_set_timer_usecs(wsi,10000000U);return 0;
    }
    case LWS_CALLBACK_HTTP_BODY:{
        if(!s)return -1;
        if(s->response)return 0;
        if(!s->waiting)return -1;
        int64_t now=monotonic_ms();
        if(now<0||now>=s->body_deadline)return reply(wsi,s,408U,"{\"detail\":\"egress request body deadline exceeded\"}");
        if(len>s->expected_body-s->used)return reply(wsi,s,400U,"{\"detail\":\"ambiguous request body framing\"}");
        if(len>BODY_CAP-s->used){
            s->close_after=true;return reply(wsi,s,413U,"{\"detail\":\"egress request body is too large\"}");
        }
        if(len)memcpy(s->body+s->used,in,len);
        s->used+=len;return 0;
    }
    case LWS_CALLBACK_HTTP_BODY_COMPLETION:{
        if(!s)return -1;
        if(s->response||s->work)return 0;
        if(!s->waiting)return -1;
        int64_t now=monotonic_ms();
        if(now<0||now>=s->body_deadline)return reply(wsi,s,408U,"{\"detail\":\"egress request body deadline exceeded\"}");
        if(s->used!=s->expected_body)return reply(wsi,s,400U,"{\"detail\":\"ambiguous request body framing\"}");
        return start_worker(wsi,s,c);
    }
    case LWS_CALLBACK_TIMER:
        if(!s)return -1;
        if(s->work)return finish_worker(wsi,s);
        if(s->waiting){
            s->close_after=true;return reply(wsi,s,408U,"{\"detail\":\"egress request body deadline exceeded\"}");
        }
        return 0;
    case LWS_CALLBACK_HTTP_WRITEABLE:return s?write_body(wsi,s):-1;
    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:case LWS_CALLBACK_CLOSED_HTTP:if(s)reset(s);return 0;
    default:return lws_callback_http_dummy(wsi,reason,user,in,len);
    }
}
int main(int argc,char **argv){
    if(argc!=4||strcmp(argv[1],"--fixture-only")||!vr_egress_fixture_private_net(argv[2],argv[3]))return 2;
    context c={0};atomic_init(&c.active,0U);if(!make_token(c.expected))return 2;
    if(curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK)return 2;
    static const struct lws_protocols protocols[]={{"http",callback,sizeof(session),0,0,NULL,0},{NULL,NULL,0,0,0,NULL,0}};
    struct lws_context_creation_info info={0};info.port=18198;info.iface="127.0.0.1";
    info.protocols=protocols;info.user=&c;info.uid=(uid_t)-1;info.gid=(gid_t)-1;
    struct sigaction sa={0};sa.sa_handler=stop_signal;sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM,&sa,NULL);sigaction(SIGINT,&sa,NULL);
    lws_set_log_level(LLL_ERR|LLL_WARN,NULL);
    struct lws_context *ctx=lws_create_context(&info);int rc=ctx?0:2;
    if(ctx){
        while(!stop){if(lws_service(ctx,50)<0){rc=2;break;}}
        lws_context_destroy(ctx);
    }
    for(unsigned i=0;i<500U&&atomic_load_explicit(&c.active,memory_order_acquire);++i)pause_ms(10U);
    /* Never free curl global state while a worker can still access it. */
    if(atomic_load_explicit(&c.active,memory_order_acquire))return 2;
    curl_global_cleanup();OPENSSL_cleanse(c.expected,sizeof(c.expected));return rc;
}
