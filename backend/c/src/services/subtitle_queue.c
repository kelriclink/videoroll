#define _GNU_SOURCE
#include <yyjson.h>
#include "videoroll/workdir_cleanup_lock.h"
#include "videoroll/subtitle_queue.h"
#include "videoroll/json.h"
#include "queue_limits.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdatomic.h>
#include "subtitle_asr_status.h"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

/* Limit queue-owned SQL only, not the shared pool or other services.
 * SQL timeout bounds DB locks/slow statements, not a broken transport;
 * the HTTP adapter executes this service off the event loop. */
static bool queue_query(vr_db_pool *db,const char *sql,int count,const char *const params[],
                        bool commit,vr_db_result **result,vr_error *e) {
    vr_db_transaction *tx=NULL;
    vr_db_result *set=NULL;
    *result=NULL;
    if (!vr_db_transaction_begin(db,&tx,e)) return false;
    if (!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&set,e)) {
        vr_db_transaction_rollback(tx);return false;
    }
    vr_db_result_free(set);
    if (!vr_db_transaction_query(tx,sql,count,params,result,e)) {
        vr_db_transaction_rollback(tx);return false;
    }
    if (!commit) {vr_db_transaction_rollback(tx);return true;}
    if (vr_db_transaction_commit(tx,e)) return true;
    vr_db_result_free(*result);*result=NULL;return false;
}

/* Capture observed_at before reading PostgreSQL, as the original does.
 * Keep nanoseconds (Chrono's adaptive 0/3/6/9 digits) and pass exact epoch
 * components to SQL so oldest age is measured against the same instant. */
static bool observed_time(char timestamp[64],char seconds[32],char nanos[16],vr_error *e) {
    struct timespec ts;struct tm tm;
    char date[32];
    if (clock_gettime(CLOCK_REALTIME,&ts)!=0 || !gmtime_r(&ts.tv_sec,&tm) ||
        !strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%S",&tm)) {
        vr_error_set(e,VR_ERROR_INTERNAL,"broker observation time unavailable");
        return false;
    }
    int n;
    if (ts.tv_nsec==0) n=snprintf(timestamp,64,"%sZ",date);
    else if (ts.tv_nsec%1000000==0) n=snprintf(timestamp,64,"%s.%03ldZ",date,ts.tv_nsec/1000000);
    else if (ts.tv_nsec%1000==0) n=snprintf(timestamp,64,"%s.%06ldZ",date,ts.tv_nsec/1000);
    else n=snprintf(timestamp,64,"%s.%09ldZ",date,ts.tv_nsec);
    int s=snprintf(seconds,32,"%lld",(long long)ts.tv_sec);
    int f=snprintf(nanos,16,"%ld",ts.tv_nsec);
    return n>0 && n<64 && s>0 && s<32 && f>0 && f<16;
}

bool vr_subtitle_broker_snapshot(vr_db_pool *db,char **response,vr_error *e) {
    /* Eligibility and precedence from original broker_snapshot (not a claim):
     * live/external work wins over retry exhaustion; expired publish is
     * ambiguous even if exhausted; deferred jobs are not ready. */
    static const char sql[]=
        "WITH current_jobs AS ("
        " SELECT j.*, (j.state='running' AND j.lease_until>now()) AS live,"
        " (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now())) AS expired"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id"
        " WHERE w.state='running' AND (w.current_stage=j.stage OR (j.stage='dubbing'"
        " AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb)))"
        " AND w.generation=j.generation AND t.runtime_owner='rust' AND t.status::text<>'canceled'"
        " AND j.state IN ('pending','running','awaiting')"
        "), classified AS ("
        " SELECT *,CASE WHEN state='awaiting' THEN 'awaiting' WHEN live THEN 'active'"
        " WHEN expired AND stage='publish' THEN 'unknown' WHEN attempts>=max_attempts THEN 'exhausted'"
        " WHEN state='pending' AND available_at>now() THEN 'delayed'"
        " WHEN (state='pending' AND available_at<=now()) OR expired THEN 'ready'"
        " ELSE 'unknown' END AS bucket FROM current_jobs"
        "), grouped AS ("
        " SELECT stage AS name,COUNT(*) FILTER (WHERE bucket='ready')::bigint AS ready,"
        " COUNT(*) FILTER (WHERE bucket='active')::bigint AS active,"
        " COUNT(*) FILTER (WHERE bucket='awaiting')::bigint AS awaiting,"
        " COUNT(*) FILTER (WHERE bucket='delayed')::bigint AS delayed,"
        " COUNT(*) FILTER (WHERE bucket='unknown')::bigint AS unknown,"
        " COUNT(*) FILTER (WHERE bucket='exhausted')::bigint AS exhausted,"
        " COALESCE(SUM(attempts) FILTER (WHERE bucket='ready'),0)::bigint AS attempts,"
        " MIN(created_at) FILTER (WHERE bucket='ready') AS oldest"
        " FROM classified GROUP BY stage"
        ") SELECT jsonb_build_object('observed_at',$1::text,'worker_observed',false,'scheduler','rust-v2',"
        " 'queues',COALESCE((SELECT jsonb_agg(jsonb_build_object("
        " 'name','v2:'||name,'ready',ready,'reserved',NULL,'active',active,'unacked',0,'unacked_applicable',false,"
        " 'oldest_wait_seconds',CASE WHEN ready=0 THEN 0 WHEN oldest IS NULL THEN NULL"
        " ELSE GREATEST(0,trunc($2::numeric+$3::numeric/1000000000-extract(epoch FROM oldest)))::bigint END,"
        " 'ready_retry_attempts',attempts,'sampled_ready',ready,'scan_truncated',false,"
        " 'awaiting_external',awaiting,'delayed',delayed,'unknown_receipt',unknown,'exhausted',exhausted)"
        " ORDER BY name) FROM grouped),'[]'::jsonb),"
        " 'warnings',jsonb_build_array("
        " 'Ready 为满足阶段、代数、租约及尝试预算的待领取任务；实际领取仍受并发限制'::text,"
        " 'Active 依据有效租约，不等于独立 Worker 心跳验证；Awaiting 等待外部执行'::text,"
        " 'Rust PostgreSQL 队列没有 Celery Reserved / Unacked 计数'::text))::text";
    char timestamp[64],seconds[32],nanos[16];
    *response=NULL;
    if (!observed_time(timestamp,seconds,nanos,e)) return false;
    vr_db_result *result=NULL;
    if (!queue_query(db,sql,3,(const char *const[]){timestamp,seconds,nanos},false,&result,e)) return false;
    size_t length=0;
    const char *value=vr_db_result_rows(result)?vr_db_result_value(result,0,0,&length):NULL;
    if (value) {
        *response=malloc(length+1);
        if (*response) memcpy(*response,value,length+1);
    }
    vr_db_result_free(result);
    if (!*response) {
        vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"broker snapshot unavailable");return false;
    }
    return true;
}

#define QUEUE_JSON_MAX (4U*1024U*1024U)
static int64_t clamp(int64_t value,int64_t min,int64_t max) {
    return value<min?min:value>max?max:value;
}
static int64_t env_integer(const char *name,int64_t fallback,int64_t min,int64_t max) {
    const char *s=getenv(name);int64_t n;
    return clamp(s && vr_queue_parse_i64(s,strlen(s),&n)?n:fallback,min,max);
}
static bool env_is(const char *name,const char *expected) {
    const char *s=getenv(name);return s && !strcmp(s,expected);
}
bool vr_subtitle_queue_settings_snapshot(vr_db_pool *db,uint32_t worker_count,
                                          char **response,vr_error *e) {
    /* One consistent read after the original committed setting update. Do not
     * confuse legacy pending inbox entries or future native jobs with leases.
     * No claims, releases or pause updates occur here. */
    static const char sql[]=
        "WITH legacy AS (SELECT COUNT(*) FILTER (WHERE status='processing' AND lease_until>now())::bigint AS active,"
        " COUNT(*) FILTER (WHERE status='pending' OR (status='processing' AND (lease_until IS NULL OR lease_until<=now())))::bigint AS pending"
        " FROM operation_inbox WHERE operation_key LIKE 'youtube-download:%'),"
        " native AS (SELECT COUNT(*) FILTER (WHERE j.state='running' AND j.lease_until>now())::bigint AS active,"
        " COUNT(*) FILTER (WHERE j.attempts<j.max_attempts AND (j.state='pending' OR"
        " (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now()))))::bigint AS pending"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE j.stage='download' AND w.state='running' AND t.runtime_owner='rust'"
        " AND t.status::text<>'canceled' AND w.current_stage=j.stage AND w.generation=j.generation AND j.state IN ('pending','running')),"
        " pause AS (SELECT COALESCE((SELECT value_json-'samples' FROM app_settings WHERE key='workflow.global_pause'),jsonb_build_object('paused',false)) AS info)"
        " SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='workflow.youtube_download_concurrency'),'null'::jsonb)::text,"
        " jsonb_build_object('scheduler','rust-v2','paused',COALESCE(pause.info->'paused'='true'::jsonb,false),"
        " 'pause_info',pause.info,'active_downloads',legacy.active+native.active,'pending_downloads',legacy.pending+native.pending)::text"
        " FROM legacy CROSS JOIN native CROSS JOIN pause";
    vr_db_result *result=NULL;
    vr_json_document *setting=NULL,*out=NULL;
    *response=NULL;
    if (!queue_query(db,sql,0,NULL,false,&result,e)) return false;
    size_t length=0;
    const char *value=vr_db_result_value(result,0,0,&length);
    bool okay=value && vr_json_parse(value,length,QUEUE_JSON_MAX,&setting,e);
    if (okay) {
        value=vr_db_result_value(result,0,1,&length);
        okay=value && vr_json_parse(value,length,QUEUE_JSON_MAX,&out,e);
    }
    int64_t slots=env_integer("VIDEOROLL_V2_DUBBING_SLOTS",1,1,2);
    int64_t cpu_extra=env_is("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL","1") &&
        !env_is("VIDEOROLL_V2_DUBBING_BACKEND","index-echo")?
        env_integer("VIDEOROLL_V2_DUBBING_CPU_EXTRA",1,0,1):0;
    if (okay) okay=vr_json_object_set_i64(out,"download_concurrency",vr_queue_download_limit(setting),e) &&
        vr_json_object_set_i64(out,"dubbing_slots",slots,e) &&
        vr_json_object_set_i64(out,"dubbing_cpu_extra",cpu_extra,e) &&
        vr_json_object_set_u64(out,"subtitle_worker_slots",worker_count,e) &&
        vr_json_write(out,response,&length,e);
    vr_db_result_free(result);vr_json_document_free(setting);vr_json_document_free(out);
    return okay;
}
int vr_subtitle_queue_settings_write(vr_db_pool *db,uint32_t worker_count,
                                     const char *body,size_t length,char **response,
                                     const char **detail,vr_error *e) {
    vr_json_document *input=NULL;
    *response=NULL;*detail="internal server error";
    if (!vr_json_parse(body,length,QUEUE_JSON_MAX,&input,e)) {
        *detail="invalid JSON body";return 400;
    }
    /* Deserialize<DownloadUpdate>, not serde_json::Value. Duplicate known
     * keys, missing field and wrong type are extractor rejections before
     * the write gate. Rust's one-field struct also accepts a positional array. */
    vr_json_value root=vr_json_root_value(input),value=NULL;
    if (vr_json_value_is_object(input,root) && vr_json_object_key_count(input,"max_concurrent")==1)
        value=vr_json_object_get_value(input,root,"max_concurrent");
    else if (vr_json_value_is_array(input,root) && vr_json_value_size(input,root)>0)
        value=vr_json_array_get_value(input,root,0);
    int64_t n;
    if (!vr_json_value_i64(input,value,&n)) {
        vr_json_document_free(input);*detail="invalid download queue settings";return 422;
    }
    /* The typed sequence visitor consumes its sole valid field and treats
     * further elements as trailing syntax, not a field type error. */
    if (vr_json_value_is_array(input,root) && vr_json_value_size(input,root)>1) {
        vr_json_document_free(input);*detail="invalid JSON body";return 400;
    }
    vr_json_document_free(input);
    if (!env_is("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","true") &&
        !env_is("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","1")) {
        *detail="conflict: V1 download queue settings writes disabled";return 409;
    }
    if (n<1 || n>16) {
        *detail="invalid input: simultaneous downloads must be 1..16";return 400;
    }
    char number[32];
    (void)snprintf(number,sizeof(number),"%lld",(long long)n);
    vr_db_result *result=NULL;
    /* Match Rust's single durable UPSERT and preserve version on update.
     * Snapshot is a separate read after commit, so a later concurrent write
     * may be reflected and snapshot failure does not undo the committed value. */
    if (!queue_query(db,"INSERT INTO app_settings(key,value_json,version)"
        " VALUES('workflow.youtube_download_concurrency',jsonb_build_object('max_concurrent',$1::bigint),1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",
        1,(const char *const[]){number},true,&result,e)) return 500;
    vr_db_result_free(result);
    return vr_subtitle_queue_settings_snapshot(db,worker_count,response,e)?200:500;
}

/* Local status-only IPC. This never spawns the broker, acquires accelerator
 * resources, or sends an invoke request. A single 2s monotonic budget covers
 * connect + complete big-endian frame write/read, including fragmented I/O. */
#define ASR_STATUS_MAX (12U*1024U*1024U)
static int64_t asr_status_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)!=0) return -1;
    return (int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
}
static bool asr_status_wait(int fd,short events,int64_t deadline,const atomic_bool *cancel) {
    for (;;) {
        int64_t now=asr_status_ms();
        if (now<0 || now>=deadline || (cancel && atomic_load(cancel))) return false;
        int timeout=(int)(deadline-now);
        if (timeout>100) timeout=100;
        struct pollfd p={.fd=fd,.events=events};
        int got=poll(&p,1,timeout);
        if (got>0) return (p.revents&events)!=0;
        if (got<0 && errno!=EINTR) return false;
    }
}
static bool asr_status_io(int fd,void *data,size_t len,bool send_bytes,int64_t deadline,
                          const atomic_bool *cancel) {
    unsigned char *p=data;
    while (len) {
        if (!asr_status_wait(fd,send_bytes?POLLOUT:POLLIN,deadline,cancel)) return false;
        ssize_t n=send_bytes?send(fd,p,len,MSG_NOSIGNAL):recv(fd,p,len,0);
        if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
        if (n<=0) return false;
        p+=(size_t)n;len-=(size_t)n;
    }
    return true;
}
/* serde_json::Deserializer starts with remaining_depth=128 and rejects
 * the container that decrements it to zero. Enforce the same 127 limit
 * before yyjson parse, even in ignored fields. Quotes and escapes matter;
 * full syntax/UTF-8 validation remains with the parser. */
static bool asr_json_depth_ok(const char *body,size_t bytes) {
    unsigned depth=0;
    bool quoted=false,escaped=false;
    for(size_t i=0;i<bytes;i++) {
        unsigned char c=(unsigned char)body[i];
        if(quoted) {
            if(escaped) escaped=false;
            else if(c=='\\') escaped=true;
            else if(c=='"') quoted=false;
        } else if(c=='"') quoted=true;
        else if(c=='{' || c=='[') {
            if(++depth>127U) return false;
        } else if(c=='}' || c==']') {
            if(!depth) return false;
            --depth;
        }
    }
    return depth==0U && !quoted;
}
/* A live C worker owns an exclusive lock on its immutable snapshot.
 * Ignore unlocked files left by exited workers. Older installations can
 * still expose the read-only status socket when no C snapshot exists. */
static vr_json_document *worker_status(int fd){
    vr_json_document *doc=NULL;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077)||st.st_nlink!=1||
       st.st_size<=0||st.st_size>65536||flock(fd,LOCK_SH|LOCK_NB)==0||errno!=EWOULDBLOCK)return NULL;
    size_t n=(size_t)st.st_size;char *body=malloc(n);
    vr_error ignored={0};
    if(body&&read(fd,body,n)==(ssize_t)n&&asr_json_depth_ok(body,n))
        (void)vr_json_parse(body,n,65536,&doc,&ignored);
    free(body);return doc;
}
static vr_json_document *asr_status_fetch(const char *root,const atomic_bool *cancel) {
    struct sockaddr_un addr={.sun_family=AF_UNIX};
    if (!root || !*root || (cancel && atomic_load(cancel))) return NULL;
    int base=open(root,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    if(base>=0){
        int file=openat(base,VR_ASR_STATUS_FILE,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        close(base);
        if(file>=0){vr_json_document *doc=worker_status(file);close(file);return doc;}
    }
    size_t len=strlen(root);
    int n=snprintf(addr.sun_path,sizeof(addr.sun_path),"%s%s.asr-broker-v1/ipc.sock",root,
                   root[len-1]=='/'?"":"/");
    if (n<0 || (size_t)n>=sizeof(addr.sun_path)) return NULL;
    int64_t now=asr_status_ms();
    if (now<0) return NULL;
    const int64_t deadline=now+2000;
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if (fd<0) return NULL;
    vr_json_document *doc=NULL;
    char *body=NULL;
    int rc=connect(fd,(struct sockaddr *)&addr,sizeof(addr));
    if (rc!=0) {
        if (errno!=EINPROGRESS) goto done;
        if (!asr_status_wait(fd,POLLOUT,deadline,cancel)) goto done;
        int status=0;socklen_t size=sizeof(status);
        if (getsockopt(fd,SOL_SOCKET,SO_ERROR,&status,&size)!=0 || status!=0) goto done;
    }
    unsigned char request[]={0,0,0,15,'{','"','o','p','"',':','"','s','t','a','t','u','s','"','}'};
    unsigned char header[4];
    if (!asr_status_io(fd,request,sizeof(request),true,deadline,cancel) ||
        !asr_status_io(fd,header,sizeof(header),false,deadline,cancel)) goto done;
    uint32_t bytes=((uint32_t)header[0]<<24)|((uint32_t)header[1]<<16)|((uint32_t)header[2]<<8)|header[3];
    if (!bytes || bytes>ASR_STATUS_MAX) goto done;
    body=malloc(bytes);
    if (!body || !asr_status_io(fd,body,bytes,false,deadline,cancel) ||
        !asr_json_depth_ok(body,bytes)) goto done;
    vr_error ignored;
    (void)vr_json_parse(body,bytes,ASR_STATUS_MAX,&doc,&ignored);
done:
    free(body);close(fd);return doc;
}
bool vr_subtitle_asr_runtime_read(vr_db_pool *db,const char *root,
                                   const atomic_bool *cancel,char **response,vr_error *error) {
    /* Read the inference owner's snapshot and merge live task assignments. */
    static const char offline[]="{\"state\":\"offline\",\"transport\":\"unix-framed-json\",\"backends\":[]}";
    static const char empty[]="{}";
    static const char cuda[]="{\"available\":true,\"resident\":false,\"loaded\":false}";
    static const char sql[]=
        "WITH assignments AS (SELECT COALESCE(jsonb_agg(jsonb_build_object('task_id',j.task_id,"
        " 'engine',j.result#>>'{asr_assignment,engine}','reason',j.result#>>'{asr_assignment,reason}',"
        " 'mode',j.result#>>'{asr_assignment,mode}')),'[]'::jsonb)::text AS body"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='subtitle' AND j.state='running'"
        " AND j.lease_until>clock_timestamp() AND w.state='running' AND w.generation=j.generation AND j.result ? 'asr_assignment')"
        " SELECT CASE WHEN octet_length(body)<=4194304 THEN body ELSE NULL END FROM assignments";
    *response=NULL;
    vr_json_document *status=asr_status_fetch(root,cancel),*snapshot=NULL,*assignments=NULL,*cuda_doc=NULL;
    vr_db_result *rows=NULL;
    bool ok=false,accepted=false;
    if(cancel&&atomic_load(cancel))goto done;
    if(status) {
        vr_json_value value=vr_json_root_value(status);
        (void)vr_json_value_is_bool(status,vr_json_object_get_last_value(status,value,"ok"),&accepted);
    }
    if(accepted){
        vr_json_value result=vr_json_object_get_last_value(status,vr_json_root_value(status),"result");
        if(!result||vr_json_value_is_null(status,result)){
            if(!vr_json_parse(empty,sizeof(empty)-1U,QUEUE_JSON_MAX,&snapshot,error))goto done;
        }else if(vr_json_value_is_object(status,result)){
            if(!vr_json_clone_object_last(status,result,&snapshot,error))goto done;
        }else{
            /* Rust's string indexing assignment panics for non-null scalar/
             * array. Reject malformed successful frames rather than reproduce. */
            vr_error_set(error,VR_ERROR_INTERNAL,"invalid ASR broker status result");goto done;
        }
    }else if(!vr_json_parse(offline,sizeof(offline)-1U,QUEUE_JSON_MAX,&snapshot,error))goto done;
    if(!queue_query(db,sql,0,NULL,false,&rows,error))goto done;
    size_t n=0;
    const char *body=vr_db_result_rows(rows)==1?vr_db_result_value(rows,0,0,&n):NULL;
    if(!body||!vr_json_parse(body,n,QUEUE_JSON_MAX,&assignments,error)||
       !vr_json_parse(cuda,sizeof(cuda)-1U,QUEUE_JSON_MAX,&cuda_doc,error))goto done;
    if(!vr_json_object_copy_value(snapshot,"assignments",assignments,vr_json_root_value(assignments),error))goto done;
    if(!vr_json_object_has(snapshot,"cuda_runtime")&&
       !vr_json_object_copy_value(snapshot,"cuda_runtime",cuda_doc,vr_json_root_value(cuda_doc),error))goto done;
    if(!vr_json_write(snapshot,response,&n,error))goto done;
    if(n>QUEUE_JSON_MAX){free(*response);*response=NULL;vr_error_set(error,VR_ERROR_INTERNAL,"ASR status projection exceeds limit");goto done;}
    ok=true;
done:
    vr_db_result_free(rows);
    vr_json_document_free(status);vr_json_document_free(snapshot);
    vr_json_document_free(assignments);vr_json_document_free(cuda_doc);
    return ok;
}
typedef struct {
    char id[37]; /* empty represents JSON null, otherwise canonical UUID */
    size_t index;
    bool matched;
    vr_json_value wait;
} asr_wait_row;
typedef struct {
    asr_wait_row *rows;
    size_t count;
} asr_wait_rows;
static bool asr_text_equal(const vr_json_document *doc,vr_json_value value,const char *word) {
    const char *text=NULL;size_t n=0;
    return vr_json_value_is_string(doc,value,&text,&n) && strlen(word)==n && memcmp(text,word,n)==0;
}
static bool asr_collect_rows(const vr_json_document *doc,vr_json_value row,size_t i,void *opaque) {
    asr_wait_rows *rows=opaque;
    if (!asr_text_equal(doc,vr_json_object_get_value(doc,row,"state"),"running") ||
        !asr_text_equal(doc,vr_json_object_get_value(doc,row,"stage"),"subtitle")) return true;
    const char *id=NULL;size_t len=0;
    vr_json_value v=vr_json_object_get_value(doc,row,"native_job_id");
    asr_wait_row *out=&rows->rows[rows->count];
    if (vr_json_value_is_string(doc,v,&id,&len) && len==36U && !memchr(id,0,len)) {
        memcpy(out->id,id,len);out->id[36]=0;
    } else if (v && !vr_json_value_is_null(doc,v)) return true;
    out->index=i;rows->count++;return true;
}
static int asr_row_cmp(const void *a,const void *b) {
    const asr_wait_row *x=a,*y=b;
    int c=strcmp(x->id,y->id);
    return c?c:x->index<y->index?-1:x->index>y->index?1:0;
}
static bool asr_collect_wait(const vr_json_document *doc,vr_json_value wait,size_t index,void *opaque) {
    (void)index;
    asr_wait_rows *map=opaque;
    vr_json_value job=vr_json_object_get_last_value(doc,wait,"job_id");
    char key[37]={0};
    const char *text=NULL;size_t n=0;
    if (vr_json_value_is_string(doc,job,&text,&n) && n==36U && !memchr(text,0,n)) memcpy(key,text,n);
    else if (job && !vr_json_value_is_null(doc,job)) return true;
    /* Rust finds the first task in display order for a matching value;
     * later wait entries overwrite earlier entries for that same task. */
    size_t low=0,high=map->count;
    while (low<high) {
        size_t mid=low+(high-low)/2;
        if(strcmp(map->rows[mid].id,key)<0) low=mid+1;else high=mid;
    }
    if(low<map->count && strcmp(map->rows[low].id,key)==0) {
        map->rows[low].matched=true;
        map->rows[low].wait=vr_json_object_get_last_value(doc,wait,"wait_ms");
    }
    return true;
}
static bool asr_collect_backend(const vr_json_document *doc,vr_json_value backend,size_t index,void *opaque) {
    (void)index;
    vr_json_value waits=vr_json_object_get_last_value(doc,backend,"admission_waits");
    if (vr_json_value_is_array(doc,waits)) return vr_json_array_visit(doc,waits,asr_collect_wait,opaque);
    return true;
}
static bool asr_overlay(const char *root,const atomic_bool *cancel,char **queue,vr_error *error) {
    vr_json_document *projection=NULL,*status=NULL;
    const size_t queue_bytes=strlen(*queue);
    if (!asr_json_depth_ok(*queue,queue_bytes)) return true; /* no unsafe mutable copy */
    bool ok=vr_json_parse(*queue,queue_bytes,QUEUE_JSON_MAX,&projection,error);
    if (!ok) return false;
    vr_json_value tasks=vr_json_object_get_value(projection,vr_json_root_value(projection),"tasks");
    size_t count=vr_json_value_size(projection,tasks);
    asr_wait_rows map={0};
    if (count) {
        map.rows=calloc(count,sizeof(*map.rows));
        if (!map.rows) {ok=false;goto done;}
        if (!vr_json_array_visit(projection,tasks,asr_collect_rows,&map)) {ok=false;goto done;}
    }
    if (!map.count) goto done;
    status=asr_status_fetch(root,cancel);
    if (!status) goto done; /* original offline fallback */
    vr_json_value value=vr_json_root_value(status);
    bool accepted=false;
    if (!vr_json_value_is_bool(status,vr_json_object_get_last_value(status,value,"ok"),&accepted) || !accepted) goto done;
    vr_json_value result=vr_json_object_get_last_value(status,value,"result");
    vr_json_value backends=vr_json_object_get_last_value(status,result,"backends");
    if (!vr_json_value_is_array(status,backends)) goto done;
    qsort(map.rows,map.count,sizeof(*map.rows),asr_row_cmp);
    if(!vr_json_array_visit(status,backends,asr_collect_backend,&map)) {ok=false;goto done;}
    bool changed=false;
    for(size_t i=0;i<map.count;i++) if(map.rows[i].matched) {
        ok=vr_json_object_array_object_copy_value(projection,"tasks",map.rows[i].index,
                "gpu_admission_wait_ms",status,map.rows[i].wait,error) &&
           vr_json_object_array_object_set_string(projection,"tasks",map.rows[i].index,
                "waiting_reason","等待 ASR 推理资源",strlen("等待 ASR 推理资源"),error);
        if(!ok) goto done;
        changed=true;
    }
    if (changed) {
        char *merged=NULL;size_t size=0;
        ok=vr_json_write(projection,&merged,&size,error);
        if (ok && size<=QUEUE_JSON_MAX) {free(*queue);*queue=merged;}
        else {free(merged);ok=false;}
    }
done:
    free(map.rows);vr_json_document_free(status);vr_json_document_free(projection);
    return ok;
}

/* Read-only task queue: original SQL candidate selection and event history.
 * Native vs legacy precedence is projected explicitly. ASR wait overlay
 * is sourced only from the local framed status request. */
bool vr_subtitle_task_queue_read(vr_db_pool *db,uint32_t worker_count,int64_t limit,const char *storage_root,const atomic_bool *cancel,char **response,vr_error *e) {
    static const char *const sql_parts[]={
        "WITH selected AS (WITH candidates AS ( "
        "        SELECT j.task_id FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "          WHERE w.state='running' AND w.current_stage=j.stage AND w.generation=j.generation "
        "            AND j.state IN ('pending','running','awaiting') "
        "        UNION "
        "        SELECT task_id FROM render_jobs WHERE status::text IN('queued','running') "
        "        UNION "
        "        SELECT task_id FROM subtitle_jobs WHERE status::text IN('queued','running') "
        "        UNION "
        "        SELECT task_id FROM pipeline_runs "
        "          WHERE workflow_name='VideoPipelineV1' "
        "          AND state IN('submitting','submitted','running','cancel_requested','launch_failed') "
        "        UNION "
        "        SELECT (substring(operation_key from 18))::uuid AS task_id FROM operation_inbox "
        "          WHERE operation_key ~ '^youtube-download:[0-9a-fA-F-]{36}$' "
        "          AND status IN ('pending','processing') "
        "      ) "
        "      SELECT t.id AS task_id,t.priority,t.created_at AS task_created,t.updated_at AS task_updated, "
        "             t.error_message AS task_error,t.status::text AS task_status,COALESCE(t.publish_meta_json->>'title',t.publish_meta_json#>>'{meta,title}',t.source_url) AS task_title, "
        "             v.result AS v_result,v.id AS v_id,v.stage AS v_stage,v.state AS v_state, "
        "             v.lease_until AS v_lease,v.last_error AS v_error,v.attempts AS v_attempts,v.max_attempts AS v_max_attempts,v.available_at AS v_available, "
        "             v.created_at AS v_created,v.updated_at AS v_updated, "
        "             sv.id AS subtitle_id,sv.status::text AS subtitle_state, "
        "             sv.progress AS subtitle_progress,sv.error_message AS subtitle_error, "
        "             sv.created_at AS subtitle_created,sv.updated_at AS subtitle_updated, "
        "             rj.id AS render_id,rj.subtitle_job_id AS render_subtitle_id, "
        "             rj.status::text AS render_state,rj.progress AS render_progress, "
        "             rj.error_message AS render_error,rj.created_at AS render_created, ",
        "             rj.updated_at AS render_updated, "
        "             p.state AS pipeline_state,p.error_message AS pipeline_error, "
        "             p.created_at AS pipeline_created,p.updated_at AS pipeline_updated, "
        "             d.status AS download_state,d.lease_until AS download_lease, "
        "             d.last_error AS download_error,d.created_at AS download_created, "
        "             d.updated_at AS download_updated, "
        "             prog.percent AS download_progress "
        "      FROM tasks t JOIN candidates c ON c.task_id=t.id "
        "      LEFT JOIN LATERAL ( "
        "         SELECT j.id,j.stage,j.state,j.lease_until,j.last_error,j.created_at,j.updated_at,j.attempts,j.max_attempts,j.available_at,j.result "
        "         FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id "
        "         WHERE j.task_id=t.id AND t.runtime_owner='rust' AND w.state='running' "
        "             AND w.current_stage=j.stage AND w.generation=j.generation "
        "             AND j.state IN ('pending','running','awaiting') "
        "         ORDER BY w.generation DESC,j.created_at DESC LIMIT 1 "
        "      ) v ON TRUE "
        "      LEFT JOIN LATERAL ( "
        "         SELECT sj.id,sj.status,sj.progress,sj.error_message,sj.created_at,sj.updated_at "
        "         FROM subtitle_jobs sj "
        "         WHERE sj.task_id=t.id AND sj.status::text IN ('queued','running') "
        "           AND ( "
        "             (v.stage='subtitle' AND sj.id=v.id) "
        "             OR (sj.status::text='running' AND sj.lease_owner IS NOT NULL AND "
        "                sj.lease_owner<>'' AND sj.lease_until>now()) "
        "             OR EXISTS ( "
        "                SELECT 1 FROM pipeline_runs q "
        "                WHERE q.task_id=t.id AND q.workflow_name='SubtitleJobV1' "
        "                  AND q.state IN ('submitting','submitted','running','cancel_requested') "
        "                  AND q.request_json->>'job_id'=sj.id::text) "
        "           ) "
        "         ORDER BY (sj.id=v.id) DESC NULLS LAST,sj.updated_at DESC,sj.created_at DESC LIMIT 1 "
        "      ) sv ON TRUE "
        "      LEFT JOIN LATERAL ( ",
        "         SELECT r.id,r.subtitle_job_id,r.status,r.progress,r.error_message, "
        "           r.created_at,r.updated_at "
        "         FROM render_jobs r "
        "         WHERE r.task_id=t.id AND "
        "           (r.status::text='queued' OR "
        "             (r.status::text='running' AND r.lease_owner IS NOT NULL AND "
        "              r.lease_owner<>'' AND r.lease_until>now())) "
        "         ORDER BY r.updated_at DESC,r.created_at DESC LIMIT 1 "
        "      ) rj ON TRUE "
        "      LEFT JOIN LATERAL ( "
        "         SELECT state,error_message,created_at,updated_at FROM pipeline_runs p "
        "         WHERE p.task_id=t.id AND p.workflow_name='VideoPipelineV1' "
        "         AND p.state IN ('submitting','submitted','running','cancel_requested','launch_failed') "
        "         ORDER BY p.created_at DESC LIMIT 1 "
        "      ) p ON TRUE "
        "      LEFT JOIN LATERAL ( "
        "         SELECT status,lease_until,last_error,created_at,updated_at FROM operation_inbox op "
        "         WHERE op.operation_key='youtube-download:'||t.id::text "
        "           AND op.status IN ('pending','processing') "
        "         ORDER BY op.created_at ASC LIMIT 1 "
        "      ) d ON TRUE "
        "      LEFT JOIN LATERAL ( "
        "         SELECT percent FROM vr2_download_progress dp "
        "         WHERE dp.task_id=t.id AND dp.job_id=v.id LIMIT 1 "
        "      ) prog ON TRUE "
        "      WHERE t.status::text<>'canceled' "
        "        AND (v.id IS NOT NULL OR (t.runtime_owner<>'rust' AND t.status::text<>'published' AND (sv.id IS NOT NULL OR "
        "             rj.id IS NOT NULL OR p.state IS NOT NULL OR d.status IS NOT NULL))) "
        "      ORDER BY t.priority DESC,t.created_at ASC "
        "      LIMIT $1), "
        "classified AS ( "
        " SELECT *, row_number() OVER (ORDER BY priority DESC,task_created ASC) AS selection_order, "
        "   CASE WHEN v_id IS NOT NULL THEN v_state='awaiting' OR (v_state='running' AND COALESCE(extract(epoch FROM v_lease)>$2::numeric+$3::numeric/1000000000,false)) "
        "      WHEN render_id IS NOT NULL THEN render_state='running' "
        "      WHEN subtitle_id IS NOT NULL THEN subtitle_state='running' ",
        "      WHEN download_state IS NOT NULL THEN download_state='processing' AND COALESCE(extract(epoch FROM download_lease)>$2::numeric+$3::numeric/1000000000,false) "
        "      ELSE COALESCE(pipeline_state='running',false) END AS live, "
        "   CASE WHEN v_id IS NOT NULL THEN v_created WHEN render_id IS NOT NULL THEN render_created WHEN subtitle_id IS NOT NULL THEN subtitle_created "
        "      WHEN download_state IS NOT NULL THEN download_created WHEN pipeline_state IS NOT NULL THEN pipeline_created ELSE task_created END AS created, "
        "   CASE WHEN v_id IS NOT NULL THEN v_updated WHEN render_id IS NOT NULL THEN render_updated WHEN subtitle_id IS NOT NULL THEN subtitle_updated "
        "      WHEN download_state IS NOT NULL THEN download_updated WHEN pipeline_state IS NOT NULL THEN pipeline_updated ELSE task_updated END AS updated "
        " FROM selected "
        "), projected AS ( "
        " SELECT *, CASE WHEN v_id IS NOT NULL THEN CASE WHEN NOT live AND v_stage IN ('download','render','publish','dubbing') THEN 'waiting_'||v_stage ELSE v_stage END "
        "    WHEN render_id IS NOT NULL THEN CASE WHEN live THEN 'render' ELSE 'waiting_render' END "
        "    WHEN subtitle_id IS NOT NULL THEN 'subtitle' WHEN download_state IS NOT NULL THEN 'waiting_download' "
        "    WHEN pipeline_state='launch_failed' THEN 'workflow_retry' ELSE 'workflow' END AS stage, "
        " CASE WHEN v_id IS NOT NULL THEN CASE WHEN live THEN NULL "
        "    WHEN v_state='running' AND v_stage='publish' THEN '投稿租约已失效，等待未知回执核对' "
        "    WHEN v_attempts>=v_max_attempts THEN '阶段尝试次数已耗尽，等待恢复结算' "
        "    WHEN v_state='pending' AND extract(epoch FROM v_available)<=$2::numeric+$3::numeric/1000000000 THEN NULL "
        "    ELSE v_error END "
        "    WHEN render_id IS NOT NULL THEN render_error WHEN subtitle_id IS NOT NULL THEN subtitle_error WHEN download_state IS NOT NULL THEN download_error "
        "    WHEN pipeline_state='launch_failed' THEN 'Waiting to retry Hatchet launch: '||COALESCE(NULLIF(pipeline_error,''),'workflow service unavailable') "
        "    ELSE task_error END AS error, "
        " CASE WHEN v_id IS NOT NULL AND NOT live AND v_state='pending' THEN CASE WHEN extract(epoch FROM v_available)<=$2::numeric+$3::numeric/1000000000 THEN '等待调度槽位' ELSE '等待延迟重试或资源恢复' END END AS waiting, ",
        " CASE WHEN v_id IS NOT NULL THEN CASE WHEN v_stage='download' THEN COALESCE(download_progress,0) "
        "    WHEN v_stage='subtitle' AND subtitle_id=v_id THEN COALESCE(subtitle_progress,0) "
        "    WHEN v_stage='dubbing' AND live AND jsonb_typeof(v_result#>'{dubbing_progress,progress}')='number' "
        "      AND v_result#>>'{dubbing_progress,progress}' ~ '^-?[0-9]+$' THEN CASE WHEN (v_result#>>'{dubbing_progress,progress}')::numeric BETWEEN -9223372036854775808 AND 9223372036854775807 THEN LEAST(99,GREATEST(0,(v_result#>>'{dubbing_progress,progress}')::numeric))::int ELSE 0 END "
        "    WHEN v_stage='render' AND jsonb_typeof(v_result#>'{render_progress,progress}')='number' "
        "      THEN trunc(LEAST(99,GREATEST(0,(v_result#>>'{render_progress,progress}')::numeric)))::int ELSE 0 END "
        "    WHEN render_id IS NOT NULL THEN render_progress WHEN subtitle_id IS NOT NULL THEN subtitle_progress ELSE 0 END AS progress, "
        " to_char(created AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||CASE WHEN extract(microseconds FROM created)::bigint%1000000=0 THEN '' WHEN extract(microseconds FROM created)::bigint%1000=0 THEN '.'||to_char(created AT TIME ZONE 'UTC','MS') ELSE '.'||to_char(created AT TIME ZONE 'UTC','US') END||'Z' AS created_iso, "
        " to_char(updated AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||CASE WHEN extract(microseconds FROM updated)::bigint%1000000=0 THEN '' WHEN extract(microseconds FROM updated)::bigint%1000=0 THEN '.'||to_char(updated AT TIME ZONE 'UTC','MS') ELSE '.'||to_char(updated AT TIME ZONE 'UTC','US') END||'Z' AS updated_iso "
        " FROM classified "
        "), items AS ( "
        " SELECT v_id AS id, row_number() OVER (ORDER BY live DESC,priority DESC,created_iso COLLATE \"C\",selection_order) AS ord, "
        " jsonb_build_object('task_id',task_id,'state',CASE WHEN live THEN 'running' ELSE 'queued' END,'stage',stage, "
        " 'task_status',task_status,'task_title',task_title,'dubbing_progress',CASE WHEN v_stage='dubbing' THEN v_result->'dubbing_progress' END, "
        " 'render_progress',CASE WHEN v_stage IN ('dubbing','render') THEN v_result->'render_progress' END,'native_job_id',v_id, "
        " 'local_render_ready',COALESCE(v_stage='dubbing' AND v_result->'local_render_ready'='true'::jsonb,false), ",
        " 'estimated_render_seconds',CASE WHEN v_stage='dubbing' AND jsonb_typeof(v_result->'estimated_render_seconds')='number' "
        " AND v_result->>'estimated_render_seconds' ~ '^[0-9]+$' THEN CASE WHEN (v_result->>'estimated_render_seconds')::numeric<=18446744073709551615 THEN v_result->'estimated_render_seconds' END END, "
        " 'priority',priority,'subtitle_job_id',CASE WHEN v_stage='subtitle' THEN v_id WHEN v_id IS NULL AND render_id IS NOT NULL THEN COALESCE(render_subtitle_id,subtitle_id) ELSE subtitle_id END, "
        " 'render_job_id',CASE WHEN v_stage='render' THEN v_id ELSE render_id END, "
        " 'progress',LEAST(100,GREATEST(0,progress)), 'stage_elapsed_seconds',GREATEST(0,trunc($2::numeric+$3::numeric/1000000000-extract(epoch FROM created)))::bigint, "
        " 'error_message',error,'historical_error',v_error,'waiting_reason',waiting,'created_at',created_iso,'updated_at',updated_iso) AS value "
        " FROM projected "
        "), dubbing AS (SELECT j.id AS id, row_number() OVER (ORDER BY (j.state='running' AND j.lease_until>now()) DESC NULLS LAST,t.priority DESC,j.created_at) AS ord,jsonb_build_object( "
        "        'task_id',t.id,'dubbing_job_id',j.id,'native_job_id',j.id, "
        "        'task_title',COALESCE(NULLIF(title.value_json->>'translated_title',''),NULLIF(title.value_json->>'source_title',''),t.publish_meta_json->>'title',t.source_url), "
        "        'task_status',t.status::text,'priority',t.priority, "
        "        'state',CASE WHEN j.state='awaiting' OR (j.state='running' AND j.lease_until>now()) THEN 'running' ELSE 'queued' END, "
        "        'stage',CASE WHEN j.state='awaiting' OR (j.state='running' AND j.lease_until>now()) THEN 'dubbing' ELSE 'waiting_dubbing' END, "
        "        'progress',CASE WHEN jsonb_typeof(j.result#>'{dubbing_progress,progress}')='number' THEN LEAST(99,GREATEST(0,(j.result#>>'{dubbing_progress,progress}')::int)) ELSE 0 END, "
        "        'attempt',j.attempts,'max_attempts',j.max_attempts, "
        "        'dubbing_progress',j.result->'dubbing_progress','render_progress',j.result->'render_progress', "
        "        'local_render_ready',COALESCE(j.result->'local_render_ready'='true'::jsonb,false), ",
        "        'estimated_render_seconds',j.result->'estimated_render_seconds', "
        "        'stage_elapsed_seconds',GREATEST(0,EXTRACT(EPOCH FROM now()-j.created_at)::bigint), "
        "        'error_message',j.last_error,'created_at',j.created_at,'updated_at',j.updated_at) AS value "
        "        FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id "
        "        LEFT JOIN app_settings title ON title.key='task.title.'||t.id::text "
        "        WHERE j.stage='dubbing' AND j.state IN ('pending','running','awaiting') "
        "          AND w.state='running' AND w.generation=j.generation "
        "          AND (w.current_stage=j.stage OR (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb)) "
        "          AND t.runtime_owner='rust' AND t.status::text<>'canceled' "
        "        ORDER BY (j.state='running' AND j.lease_until>now()) DESC NULLS LAST,t.priority DESC,j.created_at LIMIT $1), "
        "ids AS (SELECT id FROM items WHERE id IS NOT NULL UNION SELECT id FROM dubbing), "
        "events AS ( "
        "        SELECT e.job_id,e.kind,e.created_at,e.details, "
        "          lead(e.kind) OVER part AS next_kind,lead(e.created_at) OVER part AS next_at,lead(e.details) OVER part AS next_details "
        "        FROM workflow_events e WHERE e.workflow_id IN (SELECT workflow_id FROM vr2_jobs WHERE id IN (SELECT id FROM ids)) AND e.job_id IN (SELECT id FROM ids) AND e.kind IN ('job.claimed','job.succeeded','job.failed_attempt','job.global_paused','job.infrastructure_deferred','job.local_render_ready','job.awaiting','job.operator_recovered','job.reboot_recovered') "
        "        WINDOW part AS(PARTITION BY e.job_id ORDER BY e.created_at,e.id) "
        "      ), observed AS ( "
        "        SELECT job_id,min(created_at) FILTER(WHERE kind='job.claimed') AS first_claim, "
        "          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.claimed' AND (next_kind IN ('job.succeeded','job.failed_attempt','job.global_paused','job.infrastructure_deferred','job.local_render_ready','job.awaiting') OR next_kind IS NULL) AND COALESCE(next_details->>'reason','')<>'lease_attempt_budget_exhausted') AS execution, ",
        "          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.failed_attempt' AND details->>'state'='pending') AS retry_wait, "
        "          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.infrastructure_deferred') AS infrastructure_wait, "
        "          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.global_paused') AS pause_wait, "
        "          sum(extract(epoch from COALESCE(next_at,now())-created_at)) FILTER(WHERE kind='job.local_render_ready') AS render_wait, "
        "          sum(extract(epoch from next_at-created_at)) FILTER(WHERE kind='job.claimed' AND (next_kind IN ('job.claimed','job.reboot_recovered') OR next_details->>'reason'='lease_attempt_budget_exhausted')) AS interrupted_unknown, "
        "          count(*) FILTER(WHERE kind='job.claimed') AS claims "
        "        FROM events GROUP BY job_id "
        "      ), "
        "      timing AS (SELECT j.id,jsonb_build_object( "
        "        'initial_queue_seconds',GREATEST(0,extract(epoch from COALESCE(j.started_at,now())-j.created_at)::bigint), "
        "        'observed_execution_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.execution,0)::bigint END, "
        "        'observed_retry_wait_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.retry_wait,0)::bigint END, "
        "        'observed_infrastructure_wait_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.infrastructure_wait,0)::bigint END, "
        "        'observed_pause_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.pause_wait,0)::bigint END, "
        "        'observed_render_queue_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.render_wait,0)::bigint END, "
        "        'interrupted_unattributed_seconds',CASE WHEN o.claims>0 THEN COALESCE(o.interrupted_unknown,0)::bigint END, "
        "        'partial_history',o.first_claim IS NULL OR j.started_at<o.first_claim-interval '1 second') AS value "
        "      FROM vr2_jobs j LEFT JOIN observed o ON o.job_id=j.id WHERE j.id IN (SELECT id FROM ids)) "
        "SELECT jsonb_build_object('running_count',(SELECT count(*) FROM items WHERE value->>'state'='running'), "
        " 'queued_count',(SELECT count(*) FROM items WHERE value->>'state'='queued'), ",
        " 'tasks',COALESCE((SELECT jsonb_agg(i.value||CASE WHEN t.id IS NOT NULL THEN jsonb_build_object('timing',t.value) ELSE '{}'::jsonb END ORDER BY i.ord) FROM items i LEFT JOIN timing t ON t.id=i.id),'[]'::jsonb), "
        " 'dubbing_tasks',COALESCE((SELECT jsonb_agg(i.value||CASE WHEN t.id IS NOT NULL THEN jsonb_build_object('timing',t.value) ELSE '{}'::jsonb END ORDER BY i.ord) FROM dubbing i LEFT JOIN timing t ON t.id=i.id),'[]'::jsonb))::text, "
        " EXISTS(SELECT 1 FROM projected WHERE v_state='pending' AND NOT live AND v_available IS NULL)::text ",
    };
    char timestamp[64],seconds[32],nanos[16],count[32];
    vr_db_result *result=NULL;
    char *settings=NULL,*queue=NULL;
    *response=NULL;
    if (!observed_time(timestamp,seconds,nanos,e)) return false;
    (void)snprintf(count,sizeof(count),"%lld",(long long)limit);
    size_t sql_length=1U;
    for(size_t i=0;i<sizeof(sql_parts)/sizeof(sql_parts[0]);++i) sql_length+=strlen(sql_parts[i]);
    char *sql=malloc(sql_length);
    if (!sql) {vr_error_set(e,VR_ERROR_INTERNAL,"task queue SQL allocation failed");return false;}
    char *cursor=sql;
    for(size_t i=0;i<sizeof(sql_parts)/sizeof(sql_parts[0]);++i) {
        size_t n=strlen(sql_parts[i]); memcpy(cursor,sql_parts[i],n);cursor+=n;
    }
    *cursor='\0';
    bool queried=queue_query(db,sql,3,(const char *const[]){count,seconds,nanos},false,&result,e);
    free(sql);
    if (!queried) return false;
    size_t length=0;
    const char *invalid=vr_db_result_value(result,0,1,NULL);
    const char *value=vr_db_result_value(result,0,0,&length);
    if (value && invalid && strcmp(invalid,"false")==0 && length<=QUEUE_JSON_MAX) queue=strdup(value);
    vr_db_result_free(result);
    if (!queue) {vr_error_set(e,VR_ERROR_INTERNAL,"task queue projection unavailable");return false;}
    if (!asr_overlay(storage_root,cancel,&queue,e) || !vr_subtitle_queue_settings_snapshot(db,worker_count,&settings,e)) {free(queue);return false;}
    size_t n=strlen(queue)+strlen(settings)+16U;
    if (n<=QUEUE_JSON_MAX) {
        *response=malloc(n);
        if (*response) (void)snprintf(*response,n,"{\"settings\":%s,%s",settings,queue+1);
    }
    free(queue);free(settings);
    return *response!=NULL;
}

/* The scheduler and every claimant serialize on this same transaction lock.
 * Recheck cancellation after waiting for a claimant, before any mutation. */
int vr_queue_pause_put(vr_db_pool *db,const char *body,size_t len,const atomic_bool *cancel,
                       char **response,const char **detail,bool *plain,vr_error *e){
    *plain=true;
    *detail="Failed to parse the request body as JSON";
    yyjson_doc *doc=yyjson_read(body?body:"",len,0);
    if(!doc)return 400;
    yyjson_val *root=yyjson_doc_get_root(doc),*value=NULL;
    if(yyjson_is_obj(root)&&yyjson_obj_size(root)==1)
        value=yyjson_obj_get(root,"paused");
    else if(yyjson_is_arr(root)&&yyjson_arr_size(root)==1)
        value=yyjson_arr_get_first(root);
    bool valid=yyjson_is_bool(value),paused=yyjson_is_true(value);
    yyjson_doc_free(doc);
    if(!valid){
        *detail="Failed to deserialize the JSON body into the target type";
        return 422;
    }
    *plain=false;
    *detail="internal server error";
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    int status=500;
    if(!vr_db_transaction_begin(db,&tx,e))return 500;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(atomic_load(cancel))goto done;
    const char *args[]={paused?"true":"false"};
    if(!vr_db_transaction_query(tx,
        "INSERT INTO app_settings(key,value_json,version) VALUES('workflow.global_pause',jsonb_build_object('paused',$1::boolean),1) "
        "ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now() "
        "WHERE app_settings.value_json IS DISTINCT FROM EXCLUDED.value_json",1,args,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(atomic_load(cancel))goto done;
    if(!vr_db_transaction_commit(tx,e))return 500;
    tx=NULL;
    if(!queue_query(db,"SELECT jsonb_build_object('paused',coalesce((SELECT value_json->'paused'='true'::jsonb "
        "FROM app_settings WHERE key='workflow.global_pause'),false))::text",0,NULL,false,&r,e))goto done;
    const char *json=vr_db_result_value(r,0,0,NULL);
    if(json&&(*response=strdup(json)))status=200;
done:
    vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    return status;
}

/* Only expose the manual progress object. A stale owner, malformed lease or
 * expired lease is inactive. The real writer uses a string owner. Preserve
 * explicit JSON null/bool equality; hold malformed composite/numeric owners
 * rather than equating different Serde number representations via jsonb. */
bool vr_terminal_cleanup_progress(vr_db_pool *db,char **response,vr_error *e){
    static const char sql[]=
        "WITH setting AS (SELECT (SELECT value_json FROM app_settings WHERE key='orchestrator.storage_resource_cleanup') v),"
        " data AS (SELECT CASE WHEN jsonb_typeof(v->'manual_progress')='object' THEN v->'manual_progress' "
        " ELSE jsonb_build_object('phase','idle') END p,v->'lock_owner' owner,v->>'lock_until' expiry FROM setting)"
        " SELECT (p-'owner'-'active')::text,CASE WHEN jsonb_typeof(owner) IN ('string','null','boolean') "
        "AND p->'owner'=owner THEN expiry END FROM data";
    vr_db_result *r=NULL;
    if(!queue_query(db,sql,0,NULL,false,&r,e))return false;
    size_t n=0,expiry_len=0,written=0;
    const char *json=vr_db_result_value(r,0,0,&n);
    const char *until=vr_db_result_value(r,0,1,&expiry_len);
    struct timespec now;
    vr_json_document *doc=NULL;
    bool ok=json&&clock_gettime(CLOCK_REALTIME,&now)==0&&vr_json_parse(json,n,4U*1024U*1024U,&doc,e);
    bool active=ok&&until&&vr_workdir_cleanup_lock_active(until,expiry_len,(int64_t)now.tv_sec,(uint32_t)now.tv_nsec);
    ok=ok&&vr_json_object_set_bool(doc,"active",active,e)&&vr_json_write(doc,response,&written,e);
    vr_json_document_free(doc);
    vr_db_result_free(r);
    return ok;
}
