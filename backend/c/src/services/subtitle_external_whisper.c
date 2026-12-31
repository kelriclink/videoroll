#define _POSIX_C_SOURCE 200809L
#include "subtitle_external_whisper.h"
#include "subtitle_translation_trace.h"
#include "videoroll/curl_runtime.h"
#include "videoroll/model_usage.h"

#include <curl/curl.h>
#include <openssl/evp.h>
#include <libpq-fe.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int64_t milliseconds(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC,&ts)==0?
        (int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000:0;
}

char *vr_external_whisper_url(const char *base,vr_error *error) {
    char *out=NULL,*scheme=NULL,*host=NULL,*path=NULL;
    CURLU *u=NULL;
    static const char suffix[]="/audio/transcriptions";
    if(!vr_curl_runtime_init(error))return NULL;
    if(!base||!*base||strlen(base)>2048||strpbrk(base,"?#\\"))goto done;
    for(const unsigned char *p=(const unsigned char *)base;*p;++p)
        if(*p<=0x20||*p==0x7f)goto done;
    u=curl_url();
    if(!u||curl_url_set(u,CURLUPART_URL,base,CURLU_DISALLOW_USER)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_HOST,&host,0)!=CURLUE_OK||
       curl_url_get(u,CURLUPART_PATH,&path,0)!=CURLUE_OK)goto done;
    if(strcmp(scheme,"https")&&(strcmp(scheme,"http")||
       (strcmp(host,"127.0.0.1")&&strcasecmp(host,"localhost")&&strcmp(host,"[::1]"))))goto done;
    /* Keep the configured endpoint bytes for the Rust checkpoint identity. */
    size_t n=strlen(path),len=strlen(base),s=sizeof(suffix)-1;
    while(n&&path[n-1]=='/')--n;
    if(n>=s&&!memcmp(path+n-s,suffix,s))out=strdup(base);
    else {
        out=malloc(len+s+1);
        if(out){memcpy(out,base,len);memcpy(out+len,suffix,s+1);}
    }
done:
    curl_free(scheme);curl_free(host);curl_free(path);curl_url_cleanup(u);
    if(!out)vr_error_set(error,VR_ERROR_INVALID_CONFIGURATION,
        "external Whisper endpoint requires HTTPS or loopback HTTP without URL credentials");
    return out;
}

typedef struct {
    int fd;
    uint64_t size,offset;
    struct stat identity;
    char *body;
    size_t used,capacity;
    bool oversized,sse;
    double retry_after;
    const char *json;
    const vr_model_provider *chat;
    size_t body_limit;
    vr_translation_trace *trace;
    CURL *easy;
    size_t line_start;
} transfer;

static size_t response_header(char *line,size_t size,size_t count,void *ctx){
    if(size&&count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    transfer *t=ctx;
    if(n>=5&&!strncasecmp(line,"HTTP/",5)){
        t->sse=false;
        t->retry_after=-1;
    }
    static const char content_type[]="Content-Type:";
    static const char event_stream[]="text/event-stream";
    if(n>=sizeof(content_type)-1&&!strncasecmp(line,content_type,sizeof(content_type)-1)){
        t->sse=false;
        for(size_t i=sizeof(content_type)-1;n-i>=sizeof(event_stream)-1;i++)
            if(!strncasecmp(line+i,event_stream,sizeof(event_stream)-1)){
                t->sse=true;break;
            }
    }
    if(n>12&&n<96&&!strncasecmp(line,"Retry-After:",12)){
        char value[96],*end=NULL;
        memcpy(value,line+12,n-12);value[n-12]=0;
        double seconds=strtod(value,&end);
        if(end!=value&&isfinite(seconds)&&seconds>=0&&end[strspn(end," \t\r\n")]==0)
            t->retry_after=seconds;
        else if(strchr(value,',')){
            time_t date=curl_getdate(value,NULL);
            if(date!=(time_t)-1)t->retry_after=fmax(0,difftime(date,time(NULL)));
        }
    }
    return n;
}

static bool same_wav(const transfer *t) {
    struct stat now;
    return fstat(t->fd,&now)==0&&now.st_dev==t->identity.st_dev&&now.st_ino==t->identity.st_ino&&
        now.st_size==t->identity.st_size&&now.st_ctim.tv_sec==t->identity.st_ctim.tv_sec&&
        now.st_ctim.tv_nsec==t->identity.st_ctim.tv_nsec&&now.st_mtim.tv_sec==t->identity.st_mtim.tv_sec&&
        now.st_mtim.tv_nsec==t->identity.st_mtim.tv_nsec;
}

static size_t read_wav(char *out,size_t size,size_t count,void *ctx) {
    transfer *t=ctx;
    if(size&&count>SIZE_MAX/size)return CURL_READFUNC_ABORT;
    size_t n=count*size;
    if((uint64_t)n>t->size-t->offset)n=(size_t)(t->size-t->offset);
    if(!n)return 0;
    ssize_t got;
    do {got=pread(t->fd,out,n,(off_t)t->offset);}while(got<0&&errno==EINTR);
    if(got<=0)return CURL_READFUNC_ABORT;
    t->offset+=(uint64_t)got;
    return (size_t)got;
}

static int seek_wav(void *ctx,curl_off_t offset,int origin) {
    transfer *t=ctx;
    if(origin!=SEEK_SET||offset<0||(uint64_t)offset>t->size)return CURL_SEEKFUNC_CANTSEEK;
    t->offset=(uint64_t)offset;
    return CURL_SEEKFUNC_OK;
}

static size_t write_body(char *data,size_t size,size_t count,void *ctx) {
    transfer *t=ctx;
    if(size&&count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    size_t limit=t->body_limit?t->body_limit:VR_EXTERNAL_WHISPER_BODY_MAX;
    if(n>limit-t->used){t->oversized=true;return 0;}
    if(n+t->used>t->capacity){
        size_t cap=t->capacity?t->capacity:4096;
        while(cap<n+t->used)cap*=2;
        if(cap>limit)cap=limit;
        char *body=realloc(t->body,cap);
        if(!body)return 0;
        t->body=body;t->capacity=cap;
    }
    if(n)memcpy(t->body+t->used,data,n);
    if(t->trace&&t->sse){
        long status=0;
        (void)curl_easy_getinfo(t->easy,CURLINFO_RESPONSE_CODE,&status);
        if(status>=200&&status<300){
            for(size_t i=t->used;i<t->used+n;i++)if(t->body[i]=='\n'){
                vr_translation_trace_line(t->trace,t->body+t->line_start,i-t->line_start);
                t->line_start=i+1;
            }
        }
    }
    t->used+=n;
    return n;
}

static bool form_text(curl_mime *form,const char *name,const char *text) {
    curl_mimepart *part=curl_mime_addpart(form);
    return part&&curl_mime_name(part,name)==CURLE_OK&&curl_mime_data(part,text,CURL_ZERO_TERMINATED)==CURLE_OK;
}

static bool form_setup(curl_mime *form,transfer *t,const vr_external_whisper *p,bool extended) {
    bool flac=p->backend==VR_ASR_GROQ||p->backend==VR_ASR_GENERIC;
    curl_mimepart *file=curl_mime_addpart(form);
    if(!file||curl_mime_name(file,"file")!=CURLE_OK||curl_mime_filename(file,flac?"audio.flac":"audio.wav")!=CURLE_OK||
       curl_mime_type(file,flac?"audio/flac":"audio/wav")!=CURLE_OK||
       curl_mime_data_cb(file,(curl_off_t)t->size,read_wav,seek_wav,NULL,t)!=CURLE_OK||
       !form_text(form,"model",p->model)||!form_text(form,"response_format","verbose_json")||
       (*p->language&&strcasecmp(p->language,"auto")&&!form_text(form,"language",p->language)))return false;
    if(p->backend==VR_ASR_GROQ)return form_text(form,"temperature","0");
    if(!extended)return true;
    static const char *const fields[]={"batch_size","vad_filter","vad_threshold","min_silence_duration_ms",
        "speech_pad_ms","condition_on_previous_text"};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);++i){
        yyjson_val *value=yyjson_obj_get(p->options,fields[i]);
        char *raw=yyjson_val_write(value,0,NULL);
        bool okay=raw&&form_text(form,fields[i],raw);
        free(raw);
        if(!okay)return false;
    }
    return form_text(form,"temperature","0")&&form_text(form,"beam_size","5")&&
        form_text(form,"word_timestamps","true")&&form_text(form,"no_speech_threshold","0.6")&&
        form_text(form,"log_prob_threshold","-1.0")&&form_text(form,"compression_ratio_threshold","2.4");
}

static bool wait_guard(unsigned delay,vr_storage_digest_guard guard,void *ctx,vr_error *error) {
    while(delay){
        if(!guard(ctx,error))return false;
        unsigned ms=delay>200U?200U:delay;
        struct timespec ts={0,(long)ms*1000000};
        (void)nanosleep(&ts,NULL);
        delay-=ms;
    }
    return true;
}

static void discard_notice(void *ctx,const char *message) {(void)ctx;(void)message;}

static int groq_cooling(PGconn *conn){
    PGresult *r=PQexec(conn,"SELECT 1 FROM app_settings WHERE key='runtime.asr.groq.cooldown' AND "
        "CASE WHEN jsonb_typeof(value_json->'not_before')='number' THEN "
        "(value_json->>'not_before')::double precision>extract(epoch from clock_timestamp()) ELSE false END");
    int state=r&&PQresultStatus(r)==PGRES_TUPLES_OK?PQntuples(r):-1;
    PQclear(r);return state;
}

static PGconn *provider_slot(const vr_config *config,vr_asr_backend backend,unsigned cap,vr_storage_digest_guard guard,
    void *ctx,vr_error *error) {
    const char *keys[]={"dbname","connect_timeout","application_name",NULL};
    const char *vals[]={config->database_url,"5","videoroll-c-external-whisper",NULL};
    PGconn *conn=PQconnectdbParams(keys,vals,1);
    PGresult *r=NULL;
    if(!conn||PQstatus(conn)!=CONNECTION_OK)goto failed;
    PQsetNoticeProcessor(conn,discard_notice,NULL);
    r=PQexec(conn,"SET idle_session_timeout=0; SET statement_timeout='4s'; SET lock_timeout='4s'");
    if(!r||PQresultStatus(r)!=PGRES_COMMAND_OK)goto failed;
    PQclear(r);r=NULL;
    const char *name=backend==VR_ASR_GROQ?"groq-whisper":backend==VR_ASR_CF?"cloudflare":"external-whisper";
    int64_t wait=backend==VR_ASR_CF?120:3600;
    const char *env=getenv("GROQ_ASR_GATE_WAIT_SECONDS");
    if(backend==VR_ASR_GROQ&&env&&*env){
        char *stop=NULL;long limit=strtol(env,&stop,10);
        if(!*stop&&limit>=0)wait=limit<210?210:limit>43200?43200:limit;
    }
    int64_t end=milliseconds()+wait*1000;
    for(unsigned delay=250;milliseconds()<end;delay=delay<1000?delay*2:1000){
        if(!guard(ctx,error))goto done;
        if(backend==VR_ASR_GROQ){
            int cool=groq_cooling(conn);
            if(cool<0)goto failed;
            if(cool){if(!wait_guard(delay,guard,ctx,error))goto done;continue;}
        }
        for(unsigned slot=0;slot<cap;++slot){
            char suffix[16];snprintf(suffix,sizeof(suffix),"%u",slot);
            r=PQexecParams(conn,"SELECT pg_try_advisory_lock(hashtextextended('videoroll:asr:'||$2||':'||$1,0))",
                2,NULL,(const char *const[]){suffix,name},NULL,NULL,0);
            if(!r||PQresultStatus(r)!=PGRES_TUPLES_OK||PQntuples(r)!=1)goto failed;
            bool held=!strcmp(PQgetvalue(r,0,0),"t");
            PQclear(r);r=NULL;
            if(!held)continue;
            if(backend!=VR_ASR_GROQ)return conn;
            int cooling=groq_cooling(conn);
            if(cooling<0)goto failed;
            if(!cooling)return conn;
            r=PQexec(conn,"SELECT pg_advisory_unlock_all()");
            if(!r||PQresultStatus(r)!=PGRES_TUPLES_OK)goto failed;
            PQclear(r);r=NULL;break;
        }
        if(!wait_guard(delay,guard,ctx,error))goto done;
    }
    vr_error_set(error,VR_ERROR_LOCK_BUSY,"ASR provider admission timeout");
    goto done;
failed:
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"external Whisper admission connection unavailable");
done:
    PQclear(r);PQfinish(conn);return NULL;
}

static bool slot_ping(PGconn *conn,vr_error *error) {
    PGresult *r=PQexec(conn,"SELECT 1");
    bool ok=r&&PQresultStatus(r)==PGRES_TUPLES_OK&&PQntuples(r)==1;
    PQclear(r);
    if(!ok)vr_error_set(error,VR_ERROR_UNAVAILABLE,"external Whisper admission connection lost");
    return ok;
}

static char *cloud_payload(const vr_external_whisper *p,int fd,uint64_t size){
    if(size<12||size>1100000U)return NULL;
    unsigned char *buf=malloc((size_t)size),*encoded=malloc(4*((size_t)size+2)/3+5);
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    char *body=NULL;
    if(buf&&encoded&&obj&&pread(fd,buf,(size_t)size,0)==(ssize_t)size&&!memcmp(buf,"RIFF",4)&&
       !memcmp(buf+8,"WAVE",4)&&EVP_EncodeBlock(encoded,buf,(int)size)>0&&
       yyjson_mut_obj_add_str(d,obj,"audio",(const char *)encoded)&&yyjson_mut_obj_add_str(d,obj,"task","transcribe")&&
       (!*p->language||!strcasecmp(p->language,"auto")||yyjson_mut_obj_add_str(d,obj,"language",p->language))){
        yyjson_mut_doc_set_root(d,obj);body=yyjson_mut_write(d,0,NULL);
    }
    yyjson_mut_doc_free(d);free(buf);free(encoded);return body;
}

static CURLcode request_once(const vr_external_whisper *p,transfer *t,bool extended,PGconn *conn,
    vr_storage_digest_guard guard,void *ctx,bool *canceled,long *status,vr_error *error) {
    CURL *easy=curl_easy_init();
    CURLM *multi=curl_multi_init();
    curl_mime *form=easy?curl_mime_init(easy):NULL;
    CURLcode result=CURLE_FAILED_INIT;
    bool added=false;
    t->offset=0;t->used=0;t->oversized=false;t->sse=false;t->retry_after=-1;
    char *payload=NULL;
    struct curl_slist *headers=NULL;
    if(!multi||!form)goto done;
    if(t->chat){
        t->easy=easy;
        headers=curl_slist_append(NULL,"Content-Type: application/json");
        if(!headers)goto done;
        if(t->chat->enable_thinking){
            struct curl_slist *extended_headers=curl_slist_append(headers,"Accept: text/event-stream");
            if(!extended_headers)goto done;
            headers=extended_headers;
        }
    }else if(p->backend==VR_ASR_CF){
        payload=cloud_payload(p,t->fd,t->size);
        headers=curl_slist_append(NULL,"Content-Type: application/json");
        if(!headers||!payload)goto done;
    }else if(!form_setup(form,t,p,extended))goto done;
#define SET(option,value) do {if(curl_easy_setopt(easy,option,value)!=CURLE_OK)goto done;} while(0)
    SET(CURLOPT_URL,p->endpoint);SET(CURLOPT_PROTOCOLS_STR,"https,http");
    SET(CURLOPT_NETRC,(long)CURL_NETRC_IGNORED);SET(CURLOPT_PROXY,"");SET(CURLOPT_FOLLOWLOCATION,0L);
    SET(CURLOPT_SSL_VERIFYHOST,2L);SET(CURLOPT_SSL_VERIFYPEER,1L);SET(CURLOPT_NOSIGNAL,1L);
    SET(CURLOPT_TIMEOUT,p->backend==VR_ASR_GENERIC?300L:600L);SET(CURLOPT_CONNECTTIMEOUT,30L);SET(CURLOPT_ACCEPT_ENCODING,"");
    if(t->chat){
        SET(CURLOPT_POSTFIELDS,t->json);SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_TIMEOUT,(long)t->chat->timeout_seconds);
        SET(CURLOPT_HEADERFUNCTION,response_header);SET(CURLOPT_HEADERDATA,t);
        if(!strcmp(t->chat->api_type,"index_translate")){SET(CURLOPT_USERAGENT,"Index-Translate-Client/1.0");}
    }else if(payload){SET(CURLOPT_POSTFIELDS,payload);SET(CURLOPT_HTTPHEADER,headers);SET(CURLOPT_TIMEOUT,180L);}
    else {SET(CURLOPT_MIMEPOST,form);}
    if(p->backend==VR_ASR_GROQ){
        SET(CURLOPT_TIMEOUT,180L);SET(CURLOPT_HEADERFUNCTION,response_header);SET(CURLOPT_HEADERDATA,t);
    }
    SET(CURLOPT_WRITEFUNCTION,write_body);SET(CURLOPT_WRITEDATA,t);
    if(p->secret&&*p->secret){SET(CURLOPT_HTTPAUTH,(long)CURLAUTH_BEARER);SET(CURLOPT_XOAUTH2_BEARER,p->secret);}
#undef SET
    if(curl_multi_add_handle(multi,easy)!=CURLM_OK)goto done;
    added=true;
    int running=0;
    int64_t ping=milliseconds();
    for(;;){
        if(!guard(ctx,error)){*canceled=true;break;}
        int64_t now=milliseconds();
        if(conn&&now>=ping){
            if(!same_wav(t)){vr_error_set(error,VR_ERROR_CONFLICT,"external Whisper WAV changed");*canceled=true;break;}
            if(!slot_ping(conn,error)){*canceled=true;break;}
            ping=now+10000;
        }
        if(curl_multi_perform(multi,&running)!=CURLM_OK)break;
        int remain;
        CURLMsg *msg;
        while((msg=curl_multi_info_read(multi,&remain)))if(msg->msg==CURLMSG_DONE){result=msg->data.result;goto done;}
        if(!running||curl_multi_poll(multi,NULL,0,200,NULL)!=CURLM_OK)break;
    }
done:
    if(easy)(void)curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,status);
    if(added)(void)curl_multi_remove_handle(multi,easy);
    curl_mime_free(form);curl_multi_cleanup(multi);curl_easy_cleanup(easy);free(payload);curl_slist_free_all(headers);
    return result;
}

/* DB time and an atomic max make the gate shared by workers/processes. Only
 * a digest of the resource identity is persisted, never a URL or secret. */
#define SCOPE_KEY "CASE WHEN $1::text='asr_groq' THEN 'runtime.asr.groq.cooldown' ELSE " \
    "'runtime.subtitle.cooldown.'||md5(jsonb_build_array($1::text,$2::text,$3::text)::text) END"
bool vr_subtitle_cooldown(vr_db_pool *db,const char *kind,const char *endpoint,const char *model,
    unsigned seconds,long status,vr_error *error){
    const char *read_sql="SELECT ceil((value_json->>'not_before')::numeric-extract(epoch FROM clock_timestamp()))::int,"
        " value_json->>'status' FROM app_settings WHERE key=" SCOPE_KEY
        " AND (value_json->>'not_before')::numeric>extract(epoch FROM clock_timestamp())";
    const char *write_sql="INSERT INTO app_settings(key,value_json,version) VALUES (" SCOPE_KEY ","
        " jsonb_build_object('not_before',extract(epoch FROM clock_timestamp())+$4::int,'status',$5::int),1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=CASE WHEN (app_settings.value_json->>'not_before')::numeric>"
        " (excluded.value_json->>'not_before')::numeric THEN app_settings.value_json ELSE excluded.value_json END,"
        " version=app_settings.version+1,updated_at=now()"
        " RETURNING ceil((value_json->>'not_before')::numeric-extract(epoch FROM clock_timestamp()))::int,value_json->>'status'";
    char delay[16],code[24];snprintf(delay,sizeof(delay),"%u",seconds);snprintf(code,sizeof(code),"%ld",status);
    const char *args[]={kind,endpoint,model,delay,code};
    vr_db_result *r=NULL;
    vr_error query={0};
    if(!vr_db_query_params(db,seconds?write_sql:read_sql,seconds?5:3,args,&r,&query)){
        *error=query;return false;
    }
    if(!vr_db_result_rows(r)){vr_db_result_free(r);return true;}
    long left=strtol(vr_db_result_value(r,0,0,NULL),NULL,10);
    const char *raw=vr_db_result_value(r,0,1,NULL);
    long http=raw?strtol(raw,NULL,10):0;
    vr_db_result_free(r);
    if(!seconds){
        if(http)vr_error_set(error,VR_ERROR_UNAVAILABLE,"%s cooldown HTTP %ld",kind,http);
        else vr_error_set(error,VR_ERROR_UNAVAILABLE,"%s cooldown",kind);
    }
    /* Already deferred: generic ASR/Index transport retry loops must not
     * hold their worker slot or subdivide this task while a gate is active. */
    error->code=VR_ERROR_RATE_LIMITED;
    error->retry_after_seconds=left<1?1:left>86400?86400:(unsigned)left;
    return false;
}
#undef SCOPE_KEY

static unsigned cooldown_seconds(double after){
    return (unsigned)ceil(fmin(86400.0,fmax(60.0,after)));
}

bool vr_external_whisper_request(const vr_config *config,vr_db_pool *db,const char *task,
    const vr_external_whisper *p,int fd,uint64_t bytes,vr_storage_digest_guard guard,
    void *ctx,yyjson_doc **response,vr_error *error) {
    *response=NULL;
    if(!vr_curl_runtime_init(error))return false;
    transfer t={.fd=fd,.size=bytes};
    if(!bytes||bytes>INT64_MAX||fstat(fd,&t.identity)!=0||!S_ISREG(t.identity.st_mode)||
       (uint64_t)t.identity.st_size!=bytes){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid external Whisper WAV");return false;
    }
    uint64_t cap=yyjson_get_uint(yyjson_obj_get(p->options,"max_concurrency"));
    if(p->backend==VR_ASR_GROQ||p->backend==VR_ASR_CF){
        const char *env=getenv(p->backend==VR_ASR_CF?"CLOUDFLARE_ASR_MAX_CONCURRENCY":"GROQ_ASR_MAX_CONCURRENCY");
        char *end=NULL;
        errno=0;
        long requested=env?strtol(env,&end,10):0;
        if(!env||end==env||*end||errno||requested<INT_MIN||requested>INT_MAX)requested=p->backend==VR_ASR_CF?2:1;
        cap=requested<1?1U:requested>8?8U:(unsigned)requested;
    }
    if(cap<1||cap>8)cap=1;
    if((p->backend==VR_ASR_CF&&bytes>1100000U)||(p->backend!=VR_ASR_EXTERNAL&&bytes>24U*1024U*1024U)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"ASR audio window exceeds provider limit");return false;
    }
    bool extended=p->backend==VR_ASR_EXTERNAL,okay=false;
    const char *usage=p->backend==VR_ASR_CF?"asr_cloudflare":p->backend==VR_ASR_GROQ?"asr_groq":
        p->backend==VR_ASR_GENERIC?"asr_whisper":"asr_external_whisper";
    if(!vr_subtitle_cooldown(db,usage,p->endpoint,NULL,0,0,error))return false;
    PGconn *conn=provider_slot(config,p->backend,(unsigned)cap,guard,ctx,error);
    if(!conn)return false;
    for(unsigned attempt=1; ;++attempt){
        if(!vr_subtitle_cooldown(db,usage,p->endpoint,NULL,0,0,error))break;
        int64_t start=milliseconds();
        long status=0;
        bool canceled=false;
        CURLcode code=request_once(p,&t,extended,conn,guard,ctx,&canceled,&status,error);
        if(canceled||!guard(ctx,error))break;
        vr_model_result result={.status=status,.elapsed_ms=(uint64_t)(milliseconds()-start)};
        if(t.oversized)result.outcome=VR_MODEL_OVERSIZED;
        else if(status>=100&&(status<200||status>=300))result.outcome=VR_MODEL_HTTP_ERROR;
        else if(code!=CURLE_OK)result.outcome=status?VR_MODEL_READ_ERROR:VR_MODEL_TRANSPORT_ERROR;
        else {
            result.envelope=yyjson_read(t.body,t.used,0);
            result.outcome=result.envelope?VR_MODEL_SUCCESS:VR_MODEL_INVALID_JSON;
        }
        if(code!=CURLE_FAILED_INIT){
            vr_error telemetry;
            (void)vr_model_usage_record(db,p->endpoint,p->model,usage,task,&result,&telemetry);
        }
        if(result.outcome==VR_MODEL_SUCCESS){
            if(same_wav(&t)&&slot_ping(conn,error)&&guard(ctx,error)){
                *response=result.envelope;okay=true;
            }else{
                yyjson_doc_free(result.envelope);
                if(error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_CONFLICT,"external Whisper WAV changed");
            }
            break;
        }
        if(status==429||status==502||status==503||status==504||(status==500&&t.retry_after>0)){
            vr_error_set(error,VR_ERROR_UNAVAILABLE,"ASR HTTP %ld",status);
            (void)vr_subtitle_cooldown(db,usage,p->endpoint,NULL,cooldown_seconds(t.retry_after),status,error);
            break;
        }
        if(p->backend==VR_ASR_GROQ){
            double wait=t.retry_after>=0?t.retry_after:3.0*(double)(1U<<(attempt-1U));
            wait=fmin(45.0,fmax(0.5,wait));
            bool retry=status==408||status==409||status==425||status==429||(status>=500&&status<=599)||
                (!status&&code!=CURLE_FAILED_INIT&&code!=CURLE_OK);
            if(retry&&attempt<5){
                PQfinish(conn);conn=NULL;
                if(!wait_guard((unsigned)ceil(wait*1000),guard,ctx,error)||
                   !(conn=provider_slot(config,p->backend,(unsigned)cap,guard,ctx,error)))break;
                continue;
            }
        }
        if(extended&&(status==400||status==422)){extended=false;attempt=0;continue;}
        if(p->backend==VR_ASR_EXTERNAL&&!status&&(code==CURLE_COULDNT_CONNECT||code==CURLE_COULDNT_RESOLVE_HOST)&&attempt<4){
            if(wait_guard(500U<<(attempt-1),guard,ctx,error))continue;
            break;
        }
        if(t.oversized)vr_error_set(error,VR_ERROR_UNAVAILABLE,"external Whisper response exceeds 12 MiB");
        else if(status>=300){
            bool permanent=p->backend==VR_ASR_CF&&(status==400||status==401||status==403||status==404||status==413);
            vr_error_set(error,permanent?VR_ERROR_INVALID_ARGUMENT:VR_ERROR_UNAVAILABLE,"ASR HTTP %ld",status);
        }
        else if(code==CURLE_OPERATION_TIMEDOUT||code==CURLE_COULDNT_CONNECT||code==CURLE_COULDNT_RESOLVE_HOST)
            vr_error_set(error,VR_ERROR_UNAVAILABLE,VR_ASR_CONNECTION_ERROR);
        else if(code!=CURLE_OK)vr_error_set(error,VR_ERROR_UNAVAILABLE,"ASR transport failed (%u)",(unsigned)code);
        else vr_error_set(error,VR_ERROR_UNAVAILABLE,"external Whisper response JSON invalid");
        if(result.outcome==VR_MODEL_TRANSPORT_ERROR||result.outcome==VR_MODEL_READ_ERROR||status==500)
            (void)vr_subtitle_cooldown(db,usage,p->endpoint,NULL,60,0,error);
        break;
    }
    PQfinish(conn);free(t.body);return okay;
}
bool vr_subtitle_chat_request(vr_db_pool *db,const vr_native_subtitle_lease *lease,const vr_model_provider *provider,
    const char *operation,const char *payload,vr_storage_digest_guard guard,void *ctx,
    vr_model_result *result,vr_error *e){
    *result=(vr_model_result){.outcome=VR_MODEL_LOCAL_ERROR};
    if(!vr_curl_runtime_init(e)||!guard(ctx,e))return false;
    if(!vr_subtitle_cooldown(db,"translation provider",provider->endpoint,NULL,0,0,e)||
       !vr_subtitle_cooldown(db,"translation model",provider->endpoint,provider->model,0,0,e))return false;
    bool index=!strcmp(provider->api_type,"index_translate");
    transfer t={.fd=-1,.json=payload,.chat=provider,.body_limit=index?8U*1024U*1024U:0};
    vr_external_whisper endpoint={.endpoint=provider->endpoint,.secret=provider->api_key};
    if(provider->enable_thinking)t.trace=vr_translation_trace_start(db,lease,provider->model,operation);
    bool canceled=false;long status=0;int64_t start=milliseconds();
    CURLcode code=request_once(&endpoint,&t,false,NULL,guard,ctx,&canceled,&status,e);
    if(canceled||!guard(ctx,e)){
        vr_translation_trace_finish(t.trace,false);
        free(t.body);result->outcome=VR_MODEL_CANCELED;return false;
    }
    if(t.trace&&t.sse&&code==CURLE_OK&&status>=200&&status<300&&t.line_start<t.used)
        vr_translation_trace_line(t.trace,t.body+t.line_start,t.used-t.line_start);
    result->status=status;
    result->elapsed_ms=(uint64_t)(milliseconds()-start);
    if(status&&(status<200||status>=300)){
        result->outcome=VR_MODEL_HTTP_ERROR;
        result->has_retry_after=t.retry_after>=0;
        result->retry_after=result->has_retry_after?t.retry_after:0;
        if(status==400&&code==CURLE_OK&&!t.oversized)
            result->rejection=vr_model_rejected_field(t.body,t.used);
    }
    else if(t.oversized)result->outcome=VR_MODEL_OVERSIZED;
    else if(code==CURLE_FAILED_INIT)result->outcome=VR_MODEL_LOCAL_ERROR;
    else if(code!=CURLE_OK||status<200)result->outcome=status?VR_MODEL_READ_ERROR:VR_MODEL_TRANSPORT_ERROR;
    else{
        vr_error ignored={0};
        if(vr_model_decode_chat(t.body,t.used,t.sse,
            t.body_limit?t.body_limit:VR_EXTERNAL_WHISPER_BODY_MAX,&result->envelope,&ignored))
            result->outcome=VR_MODEL_SUCCESS;
        else result->outcome=VR_MODEL_INVALID_JSON;
    }
    free(t.body);
    vr_error ignored={0};
    bool rows=!strcmp(operation,"subtitle_translate")||!strcmp(operation,"subtitle_translate_repair");
    if(rows&&result->outcome!=VR_MODEL_SUCCESS&&code!=CURLE_FAILED_INIT)
        (void)vr_model_translation_usage(db,provider->endpoint,provider->model,operation,lease->task_id,result,false,&ignored);
    else if(!rows&&code!=CURLE_FAILED_INIT)
        (void)vr_model_usage_record(db,provider->endpoint,provider->model,operation,lease->task_id,result,&ignored);
    vr_translation_trace_finish(t.trace,result->outcome==VR_MODEL_SUCCESS);
    if(result->outcome==VR_MODEL_HTTP_ERROR)
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"subtitle translation provider HTTP %ld",status);
    else if(result->outcome!=VR_MODEL_SUCCESS)
        vr_error_set(e,result->outcome==VR_MODEL_LOCAL_ERROR?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,
            "subtitle translation transport or response failed (%u)",(unsigned)result->outcome);
    /* Index has a separate bounded retry policy for transient errors. */
    if(status==429||((!index||result->has_retry_after)&&
       (result->outcome==VR_MODEL_TRANSPORT_ERROR||result->outcome==VR_MODEL_READ_ERROR||
        status==502||status==503||status==504||(status==500&&result->has_retry_after)))){
        bool limited=status==429;
        return vr_subtitle_cooldown(db,limited?"translation model":"translation provider",provider->endpoint,
            limited?provider->model:NULL,cooldown_seconds(result->retry_after),status>=400?status:0,e);
    }
    return result->outcome==VR_MODEL_SUCCESS;
}
