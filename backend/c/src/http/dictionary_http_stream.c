#define _POSIX_C_SOURCE 200809L
#include "dictionary_http_stream.h"
#include "videoroll/dictionary_import_core.h"
#include "videoroll/crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QUEUE_CAP (1024U*1024U)
#define QUEUE_HIGH (QUEUE_CAP/2U)
#define QUEUE_LOW (QUEUE_CAP/4U)
struct vr_dictionary_http_stream {
    atomic_uint refs;
    atomic_bool cancelled,done;
    vr_db_pool *db;pthread_mutex_t *db_lane;
    atomic_bool *busy;atomic_uint *inflight;
    pthread_mutex_t lock;pthread_cond_t ready;
    bool input_done;
    size_t head,used,expected,accepted;
    char boundary[71];
    unsigned char *queue;
    unsigned int status;
    char *body;
};
static void release(vr_dictionary_http_stream *s){
    if(s&&atomic_fetch_sub(&s->refs,1U)==1U){
        (void)pthread_cond_destroy(&s->ready);(void)pthread_mutex_destroy(&s->lock);
        vr_crypto_clear(s->queue,QUEUE_CAP);free(s->queue);free(s->body);free(s);
    }
}
void vr_dictionary_http_stream_cancel(vr_dictionary_http_stream **out){
    if(!out||!*out)return;
    vr_dictionary_http_stream *s=*out;*out=NULL;
    atomic_store(&s->cancelled,true);
    (void)pthread_mutex_lock(&s->lock);
    (void)pthread_cond_signal(&s->ready);
    (void)pthread_mutex_unlock(&s->lock);
    release(s);
}
static void *worker(void *arg){
    vr_dictionary_http_stream *s=arg;
    vr_dictionary_upload_stream *stream=NULL;vr_dictionary_stream_receipt *receipt=NULL;
    vr_error e;vr_error_clear(&e);
    char media[128];
    int n=snprintf(media,sizeof(media),"multipart/form-data; boundary=\"%s\"",s->boundary);
    int status=n>0&&(size_t)n<sizeof(media)?
        vr_dictionary_upload_stream_begin(media,getenv("SUBTITLE_DICTIONARY_DATA_DIR"),&s->cancelled,&stream,&e):500;
    if(status==200){
        size_t consumed=0;
        unsigned char chunk[64U*1024U];
        for(;;){
            (void)pthread_mutex_lock(&s->lock);
            while(!s->used&&!s->input_done&&!atomic_load(&s->cancelled))
                (void)pthread_cond_wait(&s->ready,&s->lock);
            if(atomic_load(&s->cancelled)){
                (void)pthread_mutex_unlock(&s->lock);
                vr_error_set(&e,VR_ERROR_UNAVAILABLE,"dictionary upload cancelled");status=503;break;
            }
            size_t take=s->used;
            if(take>sizeof(chunk))take=sizeof(chunk);
            if(take>QUEUE_CAP-s->head)take=QUEUE_CAP-s->head;
            if(take){
                memcpy(chunk,s->queue+s->head,take);
                s->head=(s->head+take)%QUEUE_CAP;s->used-=take;
            }
            bool complete=s->input_done&&!s->used;
            (void)pthread_mutex_unlock(&s->lock);
            if(take){
                if(take>s->expected-consumed){
                    vr_error_set(&e,VR_ERROR_INVALID_ARGUMENT,"malformed dictionary multipart upload");status=400;break;
                }
                consumed+=take;
                status=vr_dictionary_upload_stream_feed(stream,chunk,take,&e);
                if(status!=200)break;
            }
            if(complete){
                if(consumed!=s->expected){
                    vr_error_set(&e,VR_ERROR_INVALID_ARGUMENT,"malformed dictionary multipart upload");status=400;
                }else status=vr_dictionary_upload_stream_finish(&stream,&receipt,&e);
                break;
            }
        }
        vr_crypto_clear(chunk,sizeof(chunk));
    }
    if(stream){vr_error cleanup;if(!vr_dictionary_upload_stream_abort(&stream,&cleanup)){e=cleanup;status=500;}}
    s->status=(unsigned int)vr_dictionary_import_stream_http_result(s->db,s->db_lane,&s->cancelled,status,receipt,&s->body,&e);
    vr_dictionary_stream_receipt_free(receipt);
    atomic_uint *inflight=s->inflight;
    atomic_store(s->busy,false);
    atomic_store(&s->done,true);
    release(s);atomic_fetch_sub(inflight,1U);
    return NULL;
}
int vr_dictionary_http_stream_start(vr_db_pool *db,pthread_mutex_t *lane,atomic_bool *busy,
    atomic_uint *inflight,unsigned int limit,const char *boundary,size_t expected,vr_dictionary_http_stream **out){
    if(!db||!lane||!busy||!inflight||!out||*out||!boundary||
       !boundary[0]||strlen(boundary)>70U||strchr(boundary,'"')||strchr(boundary,'\\')||
       !expected||expected>VR_DICTIONARY_STREAM_MULTIPART_MAX)return 500;
    if(atomic_fetch_add(inflight,1U)>=limit){atomic_fetch_sub(inflight,1U);return 503;}
    vr_dictionary_http_stream *s=calloc(1,sizeof(*s));bool mutex=false,cond=false;
    if(!s)goto failed;
    s->queue=malloc(QUEUE_CAP);
    if(!s->queue||pthread_mutex_init(&s->lock,NULL)!=0)goto failed;
    mutex=true;
    if(pthread_cond_init(&s->ready,NULL)!=0)goto failed;
    cond=true;
    atomic_init(&s->refs,2U);atomic_init(&s->cancelled,false);atomic_init(&s->done,false);
    s->db=db;s->db_lane=lane;s->busy=busy;s->inflight=inflight;s->expected=expected;
    memcpy(s->boundary,boundary,strlen(boundary)+1U);
    pthread_attr_t attr;pthread_t thread;int rc=pthread_attr_init(&attr);
    if(!rc){rc=pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
        if(!rc)rc=pthread_create(&thread,&attr,worker,s);
        (void)pthread_attr_destroy(&attr);}
    if(rc)goto failed;
    *out=s;return 100;
failed:
    if(s){if(cond)(void)pthread_cond_destroy(&s->ready);if(mutex)(void)pthread_mutex_destroy(&s->lock);
        free(s->queue);free(s);}
    atomic_fetch_sub(inflight,1U);return 500;
}
int vr_dictionary_http_stream_feed(vr_dictionary_http_stream *s,const void *data,size_t n,bool *pause){
    if(!s||!pause||(!data&&n))return 400;
    *pause=false;
    if(atomic_load(&s->done))return 100; /* timer delivers early completed error */
    (void)pthread_mutex_lock(&s->lock);
    int status=100;
    if(s->input_done||n>s->expected-s->accepted)status=400;
    else if(n>QUEUE_CAP-s->used)status=503;
    else {
        size_t tail=(s->head+s->used)%QUEUE_CAP,first=n;
        if(first>QUEUE_CAP-tail)first=QUEUE_CAP-tail;
        if(first)memcpy(s->queue+tail,data,first);
        if(n>first)memcpy(s->queue,(const unsigned char*)data+first,n-first);
        s->used+=n;s->accepted+=n;*pause=s->used>=QUEUE_HIGH;
        (void)pthread_cond_signal(&s->ready);
    }
    (void)pthread_mutex_unlock(&s->lock);
    return status;
}
int vr_dictionary_http_stream_finish(vr_dictionary_http_stream *s){
    if(!s)return 400;
    if(atomic_load(&s->done))return 100;
    (void)pthread_mutex_lock(&s->lock);
    const bool okay=!s->input_done&&s->accepted==s->expected;
    if(okay){s->input_done=true;(void)pthread_cond_signal(&s->ready);}
    (void)pthread_mutex_unlock(&s->lock);
    return okay?100:400;
}
bool vr_dictionary_http_stream_low_water(vr_dictionary_http_stream *s){
    if(!s)return false;
    (void)pthread_mutex_lock(&s->lock);bool ready=s->used<=QUEUE_LOW;
    (void)pthread_mutex_unlock(&s->lock);return ready;
}
bool vr_dictionary_http_stream_result(vr_dictionary_http_stream *s,unsigned int *status,const char **body){
    if(!s||!status||!body||!atomic_load(&s->done))return false;
    *status=s->status;*body=s->body;return true;
}
