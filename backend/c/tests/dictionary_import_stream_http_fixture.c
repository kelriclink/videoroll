/* Test-only private H1 stream experiment. Not linked into vr_http. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/dictionary_import_core.h"
#include <libwebsockets.h>
#include <errno.h>
#include <stdatomic.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
extern char **environ;

enum { CHUNK=16384, CAP=262144 };
typedef struct {
    pthread_mutex_t lock; pthread_cond_t ready;
    atomic_uint refs;
    atomic_bool cancel;
    bool eof,done;
    size_t head,used;
    unsigned char queue[CAP];
    char media[512];
    char *response;
    int status;
} work;
typedef struct {
    work *job;
    uint64_t expected,received;
    int64_t deadline;
    bool paused,completed,reply,headers;
    int status;
    char *response;
} session;
static const char *root;
static vr_db_pool *database;
static pthread_mutex_t lane=PTHREAD_MUTEX_INITIALIZER;
static atomic_bool busy;
static volatile sig_atomic_t stop;
static bool inject,slow_worker;
static unsigned int pauses;
static unsigned int timeout_ms=30000;

static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void unref(work *w){
    if(atomic_fetch_sub(&w->refs,1)==1){
        pthread_cond_destroy(&w->ready);pthread_mutex_destroy(&w->lock);
        free(w->response);free(w);
        /* Slot covers both request and worker, including early worker failure. */
        atomic_store(&busy,false);
    }
}
static void detach_job(session *s,bool cancel){
    if(!s->job)return;
    work *w=s->job;s->job=NULL;
    if(cancel){
        atomic_store(&w->cancel,true);
        pthread_mutex_lock(&w->lock);pthread_cond_signal(&w->ready);pthread_mutex_unlock(&w->lock);
    }
    unref(w);
}
static int status_for(vr_error *e){
    switch(e->code){
    case VR_ERROR_INVALID_ARGUMENT:return 400;
    case VR_ERROR_CONFLICT:return 409;
    case VR_ERROR_LOCK_BUSY:case VR_ERROR_UNAVAILABLE:return 503;
    default:return 500;
    }
}
static void *run(void *arg){
    work *w=arg;unsigned char chunk[CHUNK];vr_error e;
    vr_dictionary_upload_stream *stream=NULL;vr_dictionary_stream_receipt *r=NULL;
    int status=vr_dictionary_upload_stream_begin(w->media,root,&w->cancel,&stream,&e);
    char *response=NULL;
    while(status==200&&!atomic_load(&w->cancel)){
        pthread_mutex_lock(&w->lock);
        while(!w->used&&!w->eof&&!atomic_load(&w->cancel))pthread_cond_wait(&w->ready,&w->lock);
        bool cancelled=atomic_load(&w->cancel);
        size_t n=w->used<sizeof(chunk)?w->used:sizeof(chunk);
        if(n>CAP-w->head)n=CAP-w->head;
        if(n&&!cancelled){memcpy(chunk,w->queue+w->head,n);w->head=(w->head+n)%CAP;w->used-=n;}
        pthread_mutex_unlock(&w->lock);
        if(cancelled)break;
        if(!n){status=vr_dictionary_upload_stream_finish(&stream,&r,&e);break;}
        if(slow_worker){struct timespec delay={0,1000000};nanosleep(&delay,NULL);}
        status=vr_dictionary_upload_stream_feed(stream,chunk,n,&e);
    }
    if(stream)vr_dictionary_upload_stream_abort(&stream,&e);
    if(status==200&&r&&!atomic_load(&w->cancel)){
        if(!vr_dictionary_import_persist_stream_fd(database,&lane,&w->cancel,
            r->fields_json,strlen(r->fields_json),r->filename,r->archive_path,r->fd,r->size,r->sha256,&response,&e))
            status=status_for(&e);
    }else if(status==200)status=400;
    vr_dictionary_stream_receipt_free(r);
    if(!response)response=strdup(status==200?"{}":"{\"error\":\"fixture import refused\"}");
    pthread_mutex_lock(&w->lock);
    w->response=response;w->status=status;w->done=true;
    pthread_mutex_unlock(&w->lock);
    unref(w);return NULL;
}
static int reply(struct lws *wsi,session *s,int status,char *body){
    if(!body)return -1;
    s->status=status;s->response=body;s->reply=true;
    lws_callback_on_writable(wsi);return 0;
}
static int reject(struct lws *wsi,session *s,int status){return reply(wsi,s,status,strdup("{\"error\":\"fixture refusal\"}"));}
static int header(struct lws *wsi,enum lws_token_indexes token,char *value,size_t size){
    int n=lws_hdr_total_length(wsi,token);
    if(n<=0||(size_t)n>=size||lws_hdr_copy(wsi,value,(int)size,token)!=n||memchr(value,0,(size_t)n)||value[n])return -1;
    return n;
}
static int start(struct lws *wsi,session *s){
    char media[512],length[32],boundary[71];
    if(header(wsi,WSI_TOKEN_HTTP_CONTENT_TYPE,media,sizeof(media))<0||
       !vr_dictionary_import_boundary(media,boundary)||
       header(wsi,WSI_TOKEN_HTTP_CONTENT_LENGTH,length,sizeof(length))<0||
       lws_hdr_total_length(wsi,WSI_TOKEN_HTTP_TRANSFER_ENCODING)>0)return reject(wsi,s,400);
    uint64_t n=0;
    for(const char *p=length;*p;++p){
        if(*p<'0'||*p>'9')return reject(wsi,s,400);
        unsigned int d=(unsigned int)(*p-'0');
        if(n>(VR_DICTIONARY_STREAM_MULTIPART_MAX-d)/10)return reject(wsi,s,413);
        n=n*10+d;
    }
    if(!n)return reject(wsi,s,400);
    if(atomic_exchange(&busy,true))return reject(wsi,s,503);
    work *w=calloc(1,sizeof(*w));
    if(!w){atomic_store(&busy,false);return reject(wsi,s,500);}
    if(pthread_mutex_init(&w->lock,NULL)){free(w);atomic_store(&busy,false);return reject(wsi,s,500);}
    if(pthread_cond_init(&w->ready,NULL)){pthread_mutex_destroy(&w->lock);free(w);atomic_store(&busy,false);return reject(wsi,s,500);}
    atomic_init(&w->refs,2);atomic_init(&w->cancel,false);memcpy(w->media,media,strlen(media)+1);
    pthread_attr_t a;int ec=pthread_attr_init(&a);bool ok=!ec;
    if(ok)ec=pthread_attr_setdetachstate(&a,PTHREAD_CREATE_DETACHED);
    pthread_t t;
    if(!ec){
        if(inject){inject=false;ec=EAGAIN;}
        else ec=pthread_create(&t,&a,run,w);
    }
    if(ok)pthread_attr_destroy(&a);
    if(ec){unref(w);unref(w);return reject(wsi,s,500);}
    s->job=w;s->expected=n;s->deadline=now_ms()+timeout_ms;
    lws_set_timer_usecs(wsi,10000);return 0;
}
static int cb(struct lws *wsi,enum lws_callback_reasons reason,void *user,void *in,size_t len){
    session *s=user;
    switch(reason){
    case LWS_CALLBACK_HTTP:
        if(!s||s->reply||s->job)return -1;
        if(len==7&&!memcmp(in,"/health",7))return reply(wsi,s,200,strdup("{\"ok\":true}"));
        if(len!=7||memcmp(in,"/import",7)||!lws_hdr_total_length(wsi,WSI_TOKEN_POST_URI))return reject(wsi,s,404);
        return start(wsi,s);
    case LWS_CALLBACK_HTTP_BODY: {
        if(s->reply)return 0;
        work *w=s->job;if(!w||s->completed||len>s->expected-s->received)return -1;
        if(now_ms()>=s->deadline)return -1;
        pthread_mutex_lock(&w->lock);
        if(!w->done){
            if(len>CAP-w->used){pthread_mutex_unlock(&w->lock);return -1;}
            size_t tail=(w->head+w->used)%CAP,first=CAP-tail;
            if(first>len)first=len;
            memcpy(w->queue+tail,in,first);if(first<len)memcpy(w->queue,(unsigned char*)in+first,len-first);
            w->used+=len;pthread_cond_signal(&w->ready);
            if(w->used>=CAP/2&&!s->paused){s->paused=true;++pauses;}
        }
        pthread_mutex_unlock(&w->lock);
        s->received+=len;
        if(s->paused)lws_rx_flow_control(wsi,0);
        return 0;
    }
    case LWS_CALLBACK_HTTP_BODY_COMPLETION:
        if(s->reply)return 0;
        if(!s->job||s->completed||s->received!=s->expected||now_ms()>=s->deadline)return -1;
        s->completed=true;s->deadline=now_ms()+timeout_ms;
        pthread_mutex_lock(&s->job->lock);s->job->eof=true;pthread_cond_signal(&s->job->ready);pthread_mutex_unlock(&s->job->lock);
        return 0;
    case LWS_CALLBACK_TIMER: {
        if(!s||!s->job)return 0;
        if(now_ms()>=s->deadline)return -1;
        work *w=s->job;pthread_mutex_lock(&w->lock);
        bool resume=s->paused&&(w->used<CAP/4||w->done);
        bool ready=s->completed&&w->done;
        char *body=ready&&w->response?strdup(w->response):NULL;int status=w->status;
        pthread_mutex_unlock(&w->lock);
        if(resume){s->paused=false;lws_rx_flow_control(wsi,LWS_RXFLOW_REASON_FLAG_PROCESS_NOW|LWS_RXFLOW_REASON_APPLIES_ENABLE|LWS_RXFLOW_REASON_USER_BOOL);}
        if(ready){/* Keep request ownership until close, release slot after response. */
            return reply(wsi,s,status,body);
        }
        lws_set_timer_usecs(wsi,10000);return 0;
    }
    case LWS_CALLBACK_HTTP_WRITEABLE: {
        if(!s->reply)return 0;
        size_t n=strlen(s->response);
        if(!s->headers){
            unsigned char buf[LWS_PRE+512],*p=buf+LWS_PRE,*end=buf+sizeof(buf);
            if(lws_add_http_common_headers(wsi,(unsigned)s->status,"application/json",(lws_filepos_t)n,&p,end)||
               lws_add_http_header_by_name(wsi,(const unsigned char*)"connection:",(const unsigned char*)"close",5,&p,end)||
               lws_finalize_write_http_header(wsi,buf+LWS_PRE,&p,end))return -1;
            s->headers=true;lws_callback_on_writable(wsi);return 0;
        }
        unsigned char *buf=malloc(LWS_PRE+n);
        if(!buf)return -1;
        memcpy(buf+LWS_PRE,s->response,n);
        int wrote=lws_write(wsi,buf+LWS_PRE,n,LWS_WRITE_HTTP_FINAL);free(buf);
        if(wrote!=(int)n)return -1;
        /* Force close after one response; do not permit a pipelined request. */
        return -1;
    }
    case LWS_CALLBACK_CLOSED_HTTP:
    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:
        if(s){detach_job(s,true);free(s->response);memset(s,0,sizeof(*s));}return 0;
    default:return lws_callback_http_dummy(wsi,reason,user,in,len);
    }
}
static void signal_stop(int signal){(void)signal;stop=1;}
/* Exact disposable fixture grammar; never pass an arbitrary libpq DSN or
 * a caller-supplied directory to these test-only I/O helpers. */
static bool hex_exact(const char *s,size_t n){
    if(strlen(s)!=n)return false;
    for(size_t i=0;i<n;++i)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool port_exact(const char *s,size_t n,unsigned int *port){
    if(n==0||n>5||*s=='0')return false;
    unsigned int v=0;
    for(size_t i=0;i<n;++i){if(s[i]<'0'||s[i]>'9')return false;v=v*10+(unsigned int)(s[i]-'0');}
    if(v<32768||v>65535)return false;
    *port=v;return true;
}
static bool disposable_dsn(const char *s,unsigned int *port){
    static const char prefix[]="postgresql://postgres:",host[]="@127.0.0.1:",db[]="/postgres";
    if(strncmp(s,prefix,sizeof(prefix)-1))return false;
    s+=sizeof(prefix)-1;if(strlen(s)<32+sizeof(host)-1+5+sizeof(db)-1)return false;
    char password[33];memcpy(password,s,32);password[32]=0;
    if(!hex_exact(password,32))return false;
    s+=32;if(strncmp(s,host,sizeof(host)-1))return false;
    s+=sizeof(host)-1;const char *slash=strchr(s,'/');
    if(!slash||strcmp(slash,db)||!port_exact(s,(size_t)(slash-s),port))return false;
    /* libpq can supplement URI with PGHOSTADDR/PGSERVICE etc. No PG* env
     * values are needed by this fixture; reject before any DB connection. */
    for(char **p=environ;*p;++p)if((*p)[0]=='P'&&(*p)[1]=='G')return false;
    return true;
}
static bool private_dir(const char *path,bool optional){
    struct stat st;
    if(lstat(path,&st)!=0)return optional&&errno==ENOENT;
    return S_ISDIR(st.st_mode)&&st.st_uid==geteuid()&&(st.st_mode&0777)==0700;
}
static bool disposable_root(const char *path){
    static const char prefix[]="/tmp/vr-stream-h1-",suffix[]="/c/dictionary";
    size_t n=sizeof(prefix)-1;
    if(strlen(path)!=n+8+sizeof(suffix)-1||strncmp(path,prefix,n)||strcmp(path+n+8,suffix))return false;
    for(size_t i=n;i<n+8;++i){char c=path[i];if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'))return false;}
    char parent[64];memcpy(parent,path,n+8);parent[n+8]=0;
    if(!private_dir(parent,false))return false;
    memcpy(parent+n+8,"/c",3);
    return private_dir(parent,false)&&private_dir(path,true);
}
int main(int argc,char **argv){
    const char *flag=getenv("VR_DICTIONARY_TEST_ONLY");unsigned int port=0,dbport=0;
    if(argc!=6||!flag||strcmp(flag,"1")||!port_exact(argv[1],strlen(argv[1]),&port)||
       !disposable_dsn(argv[2],&dbport)||port==dbport||!hex_exact(argv[3],48)||!disposable_root(argv[4])||
       (strcmp(argv[5],"normal")&&strcmp(argv[5],"short")&&strcmp(argv[5],"eagain")))return 2;
    root=argv[4];inject=!strcmp(argv[5],"eagain");slow_worker=!strcmp(argv[5],"normal");
    if(!strcmp(argv[5],"short"))timeout_ms=1500;
    vr_error e;vr_db_result *marker=NULL;
    if(!vr_db_pool_open(argv[2],1,3,&database,&e))return 2;
    if(!vr_db_query_params(database,"SELECT 1 FROM vr_dictionary_import_test_marker WHERE token=$1",1,
        (const char *const[]){argv[3]},&marker,&e)||vr_db_result_rows(marker)!=1){vr_db_result_free(marker);vr_db_pool_close(database);return 2;}
    vr_db_result_free(marker);
    static const struct lws_protocols protocols[]={{"http",cb,sizeof(session),CHUNK,0,NULL,0},{NULL,NULL,0,0,0,NULL,0}};
    struct lws_context_creation_info info={0};
    info.port=(int)port;info.iface="127.0.0.1";info.protocols=protocols;info.gid=(gid_t)-1;info.uid=(uid_t)-1;
    info.timeout_secs=5;info.max_http_header_data=4096;info.max_http_header_pool=8;
    signal(SIGINT,signal_stop);signal(SIGTERM,signal_stop);
    struct lws_context *context=lws_create_context(&info);if(!context){vr_db_pool_close(database);return 2;}
    while(!stop&&lws_service(context,0)>=0){}
    lws_context_destroy(context);
    /* All attached sessions cancel above; never destroy pool while worker runs. */
    while(atomic_load(&busy)){struct timespec t={0,10000000};nanosleep(&t,NULL);}
    fprintf(stderr,"fixture RX pauses=%u\n",pauses);
    vr_db_pool_close(database);return 0;
}
