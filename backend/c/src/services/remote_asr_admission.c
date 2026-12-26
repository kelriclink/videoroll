#define _GNU_SOURCE
#include "videoroll/remote_asr_admission.h"
#include <stdlib.h>
/* No constructor or runtime registration exists. Before owner inputs,
 * environment, sockets or DB, even if experimental C flags are defined. */
static bool authority(void){return false;}
static vr_remote_asr_disposition held(vr_error *e){
    if(e)vr_error_set(e,VR_ERROR_UNAVAILABLE,"remote ASR worker admission is not qualified");return VR_REMOTE_ASR_HELD;
}
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
#include <libpq-fe.h>
#include "videoroll/db.h"
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>
#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static unsigned char owner_marker,observation_marker;
struct vr_remote_asr_owner {
    const unsigned char *marker;
    vr_remote_asr_kind kind;
    vr_native_subtitle_lease lease;
    const char *unix_dir,*port,*database,*role,*system_identifier,*database_oid;
    uid_t server_uid;gid_t server_gid;pid_t server_pid;
    int32_t cap;unsigned groq_wait_seconds;
    bool immutable_config_epoch,exclusive_direct_session,immutable_process_environment;
    vr_db_pool *original_usage_pool;pthread_mutex_t *original_usage_lane;pid_t original_worker_pid;
    atomic_bool consumed; /* private registration initializes false once */
};
typedef enum {OBS_OK,OBS_HTTP,OBS_CONNECT,OBS_TIMEOUT,OBS_REQUEST,OBS_BODY,OBS_OTHER,OBS_UNKNOWN} observation_kind;
struct vr_remote_asr_observation {
    const unsigned char *marker;
    const vr_remote_asr_admission *owner;
    uint64_t sequence;
    observation_kind outcome;
    bool quiesced,usage_attempted,has_status,has_retry_after;
    unsigned status;double retry_after;
};
struct vr_remote_asr_admission {
    const vr_remote_asr_owner *owner;pthread_t thread;
    PGconn *session;
    char socket_path[sizeof(((struct sockaddr_un*)0)->sun_path)],slot_key[96];
    int backend_pid;
    int64_t deadline,next_heartbeat,attempt_end;
    uint64_t sequence,wire_claimed_sequence;
    unsigned phase_attempts;
    bool extended,locked,running,terminal,poisoned;
};
typedef enum {DB_OK,DB_REJECT,DB_UNKNOWN} db_outcome;
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static int64_t sublimit(int64_t deadline,unsigned ms){
    int64_t n=now_ms();if(n<0)return 0;
    return deadline<n+(int64_t)ms?deadline:n+(int64_t)ms;
}
static bool live(int64_t end,const atomic_bool *cancel){
    int64_t n=now_ms();return n>=0&&n<end&&(!cancel||!atomic_load(cancel));
}
static bool thread_owner(const vr_remote_asr_admission *a){return a&&pthread_equal(a->thread,pthread_self());}
static bool uuid(const char *s){
    if(!s||strnlen(s,37U)!=36U)return false;
    for(size_t i=0;i<36U;++i){char c=s[i];if(i==8||i==13||i==18||i==23){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}
    return true;
}
static bool decimal(const char *s,size_t cap){
    if(!s)return false;size_t n=strnlen(s,cap+1U);if(!n||n>cap)return false;
    for(size_t i=0;i<n;++i)if(s[i]<'0'||s[i]>'9')return false;
    return true;
}
static bool word(const char *s){
    if(!s)return false;size_t n=strnlen(s,64U);if(!n||n>=64U)return false;
    for(size_t i=0;i<n;++i){char c=s[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'))return false;}
    return true;
}
static bool unix_dir(const char *s){
    if(!s||s[0]!='/'||!s[1])return false;
    size_t n=strnlen(s,80U);if(n>=80U||s[n-1U]=='/')return false;
    for(size_t i=1;i<n;++i){char c=s[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='/'))return false;
        if(c=='/'&&s[i-1U]=='/')return false;}
    return true;
}
extern char **environ;
static bool clean_pg_environment(void){
    /* Registered worker environment must be immutable. Reject libpq
     * parameter fallback, not read or expose any variable contents. */
    for(char **p=environ;p&&*p;++p)if(!strncmp(*p,"PG",2U))return false;
    return true;
}
static bool owner_ok(const vr_remote_asr_owner *o,vr_remote_asr_kind k){
    if(!o||o->marker!=&owner_marker||o->kind!=k||!o->immutable_config_epoch||!o->exclusive_direct_session||
       !o->immutable_process_environment||o->server_uid==0||o->server_pid<=1||!unix_dir(o->unix_dir)||
       !decimal(o->port,5U)||!decimal(o->database_oid,10U)||!decimal(o->system_identifier,20U)||
       !word(o->database)||!word(o->role)||!uuid(o->lease.job_id)||!uuid(o->lease.workflow_id)||
       !uuid(o->lease.task_id)||!uuid(o->lease.lease_token)||o->lease.generation<0||o->cap<1||o->cap>8)return false;
    unsigned long port=strtoul(o->port,NULL,10);if(!port||port>65535)return false;
    return k==VR_REMOTE_ASR_EXTERNAL||k==VR_REMOTE_ASR_CLOUDFLARE||
        (k==VR_REMOTE_ASR_GROQ&&o->groq_wait_seconds>=210U&&o->groq_wait_seconds<=43200U);
}
static void quiet_notice(void *ctx,const char *message){(void)ctx;(void)message;}
static bool peer(vr_remote_asr_admission *a){
    int fd=PQsocket(a->session);if(fd<0)return false;
    struct sockaddr_un addr={0};socklen_t n=sizeof(addr);
    if(getpeername(fd,(struct sockaddr*)&addr,&n)||addr.sun_family!=AF_UNIX||
       n<=offsetof(struct sockaddr_un,sun_path)||n>sizeof(addr))return false;
    size_t bytes=(size_t)n-offsetof(struct sockaddr_un,sun_path);
    size_t len=strlen(a->socket_path);
    if(bytes!=len+1U||memcmp(addr.sun_path,a->socket_path,len)||addr.sun_path[len])return false;
    struct ucred who;socklen_t size=sizeof(who);
    return !getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&who,&size)&&size==sizeof(who)&&
        who.uid==a->owner->server_uid&&who.gid==a->owner->server_gid&&who.pid==a->owner->server_pid;
}
static bool socket_wait(PGconn *c,short events,int64_t end,const atomic_bool *cancel,short *seen){
    while(live(end,cancel)){
        int fd=PQsocket(c);if(fd<0)return false;
        struct pollfd p={.fd=fd,.events=events};int64_t n=now_ms();
        if(n<0||end<=n)return false;int64_t remain=end-n;
        int rc=poll(&p,1,remain>100?100:(int)remain);
        if(rc<0){if(errno==EINTR)continue;return false;}
        if(rc>0){if(p.revents&(POLLERR|POLLHUP|POLLNVAL))return false;
            if(p.revents&events){*seen=p.revents;return true;}}
    }
    return false;
}
static void close_no_lock(vr_remote_asr_admission *a){
    PGconn *c=a->session;a->session=NULL;a->backend_pid=0;a->slot_key[0]=0;
    if(c)PQfinish(c); /* no lock admitted, or explicit unlock ACK */
}
/* Fixed single-statement extended protocol. A command is confirmed only
 * after one expected result AND PQgetResult NULL in the exact phase.
 * Admission's existing query wrapper remains IDLE -> IDLE. */
static db_outcome query_phase(vr_remote_asr_admission *a,const char *sql,int argc,const char *const *argv,
    int64_t end,const atomic_bool *cancel,PGresult **out,PGTransactionStatusType before,PGTransactionStatusType after){
    if(!out||*out||!a->session||!live(end,cancel)||PQstatus(a->session)!=CONNECTION_OK||!peer(a)||
       PQtransactionStatus(a->session)!=before)return DB_UNKNOWN;
    PGconn *c=a->session;if(PQsendQueryParams(c,sql,argc,NULL,argv,NULL,NULL,0)!=1)return DB_UNKNOWN;
    for(;;){
        if(!live(end,cancel))return DB_UNKNOWN;
        int rc=PQflush(c);if(rc<0)return DB_UNKNOWN;if(!rc)break;
        short seen=0;if(!socket_wait(c,POLLIN|POLLOUT,end,cancel,&seen))return DB_UNKNOWN;
        if((seen&POLLIN)&&PQconsumeInput(c)!=1)return DB_UNKNOWN;
    }
    PGresult *one=NULL;db_outcome result=DB_UNKNOWN;
    for(;;){
        if(!live(end,cancel)||PQconsumeInput(c)!=1)break;
        if(PQisBusy(c)){
            short seen=0;if(!socket_wait(c,POLLIN,end,cancel,&seen))break;
            continue;
        }
        PGresult *r=PQgetResult(c);
        if(!r){
            if(one&&PQstatus(c)==CONNECTION_OK&&PQtransactionStatus(c)==after&&peer(a)){
                ExecStatusType st=PQresultStatus(one);
                result=st==PGRES_TUPLES_OK||st==PGRES_COMMAND_OK?DB_OK:DB_REJECT;
                if(result==DB_OK){*out=one;one=NULL;}
            }
            break;
        }
        ExecStatusType st=PQresultStatus(r);
        if(one||st==PGRES_COPY_IN||st==PGRES_COPY_OUT||st==PGRES_COPY_BOTH){PQclear(r);break;}
        one=r;
    }
    if(one)PQclear(one);return result;
}
static db_outcome query(vr_remote_asr_admission *a,const char *sql,int argc,const char *const *argv,
    int64_t end,const atomic_bool *cancel,PGresult **out){
    return query_phase(a,sql,argc,argv,end,cancel,out,PQTRANS_IDLE,PQTRANS_IDLE);
}
static bool field(PGresult *r,int col,const char *expect){
    return r&&PQntuples(r)==1&&col>=0&&col<PQnfields(r)&&!PQgetisnull(r,0,col)&&
        (size_t)PQgetlength(r,0,col)==strlen(expect)&&!memcmp(PQgetvalue(r,0,col),expect,strlen(expect));
}
static db_outcome scalar(vr_remote_asr_admission *a,const char *sql,int argc,const char *const *argv,
    int64_t deadline,const atomic_bool *cancel,bool *yes){
    PGresult *r=NULL;db_outcome rc=query(a,sql,argc,argv,sublimit(deadline,5000U),cancel,&r);
    if(rc==DB_OK){
        if(PQnfields(r)!=1||(!field(r,0,"t")&&!field(r,0,"f")))rc=DB_UNKNOWN;
        else *yes=field(r,0,"t");
    }
    if(r)PQclear(r);return rc;
}
static bool connect_session(vr_remote_asr_admission *a,int64_t deadline,const atomic_bool *cancel){
    if(a->session||a->locked||a->poisoned||!live(deadline,cancel)||!clean_pg_environment())return false;
    const vr_remote_asr_owner *o=a->owner;
    const char *keys[]={"host","port","dbname","user","passfile","require_auth","sslmode","gssencmode","replication","client_encoding","application_name","options",NULL};
    const char *values[]={o->unix_dir,o->port,o->database,o->role,"/dev/null","none","disable","disable","false","UTF8","videoroll-c-asr-admission",
        "-csearch_path=pg_catalog,public -cidle_session_timeout=0 -cstatement_timeout=5000 -clock_timeout=3000 -ctimezone=UTC",NULL};
    int64_t end=sublimit(deadline,10000U);
    a->session=PQconnectStartParams(keys,values,0);
    if(!a->session||PQstatus(a->session)==CONNECTION_BAD)goto fail;
    PQsetNoticeProcessor(a->session,quiet_notice,NULL);
    PostgresPollingStatusType state=PGRES_POLLING_WRITING;
    while(live(end,cancel)){
        short seen=0;
        if(state==PGRES_POLLING_READING||state==PGRES_POLLING_WRITING){
            if(!socket_wait(a->session,state==PGRES_POLLING_READING?POLLIN:POLLOUT,end,cancel,&seen))goto fail;
        }else if(state!=PGRES_POLLING_ACTIVE)goto fail;
        state=PQconnectPoll(a->session);
        if(state==PGRES_POLLING_OK)break;
        if(state==PGRES_POLLING_FAILED)goto fail;
    }
    if(state!=PGRES_POLLING_OK||!live(end,cancel)||PQstatus(a->session)!=CONNECTION_OK||!peer(a)||
       PQsetnonblocking(a->session,1)||PQisnonblocking(a->session)!=1)goto fail;
    a->backend_pid=PQbackendPID(a->session);if(a->backend_pid<=1)goto fail;
    char pid[32];int len=snprintf(pid,sizeof(pid),"%d",a->backend_pid);if(len<0||(size_t)len>=sizeof(pid))goto fail;
    static const char identity_sql[]="SELECT current_database()::text,current_user::text,session_user::text,pg_backend_pid()::text,"
      "(SELECT oid::text FROM pg_database WHERE datname=current_database()),(SELECT system_identifier::text FROM pg_control_system()),"
      "current_setting('idle_session_timeout'),current_setting('client_encoding')";
    PGresult *r=NULL;db_outcome rc=query(a,identity_sql,0,NULL,sublimit(deadline,5000U),cancel,&r);
    bool ok=rc==DB_OK&&PQnfields(r)==8&&field(r,0,o->database)&&field(r,1,o->role)&&field(r,2,o->role)&&field(r,3,pid)&&
        field(r,4,o->database_oid)&&field(r,5,o->system_identifier)&&field(r,6,"0")&&field(r,7,"UTF8");
    if(r)PQclear(r);if(ok)return true;
fail:close_no_lock(a);return false;
}
static db_outcome lease(vr_remote_asr_admission *a,int64_t end,const atomic_bool *cancel,bool *ok){
    const vr_native_subtitle_lease *l=&a->owner->lease;char generation[32];
    int n=snprintf(generation,sizeof(generation),"%d",l->generation);if(n<0||(size_t)n>=sizeof(generation))return DB_REJECT;
    static const char sql[]="SELECT EXISTS(SELECT 1 FROM public.vr2_jobs j JOIN public.vr2_workflows w ON w.id=j.workflow_id "
        "WHERE j.id=$1::uuid AND j.lease_token=$2::uuid AND j.state='running' AND j.lease_until>now() AND w.state='running' "
        "AND j.workflow_id=$3::uuid AND j.task_id=$4::uuid AND w.task_id=j.task_id AND j.generation=$5::integer "
        "AND w.generation=j.generation AND j.stage='subtitle' AND w.current_stage=j.stage)";
    return scalar(a,sql,5,(const char *const[]){l->job_id,l->lease_token,l->workflow_id,l->task_id,generation},end,cancel,ok);
}
static db_outcome lock_proof(vr_remote_asr_admission *a,int64_t end,const atomic_bool *cancel,bool *ok){
    if(!a->session||!a->locked||!a->slot_key[0]||PQbackendPID(a->session)!=a->backend_pid)return DB_UNKNOWN;
    static const char sql[]="WITH k AS (SELECT hashtextextended($1::text,0) AS h) SELECT count(*)=1 AND "
      "count(*) FILTER (WHERE objsubid=1 AND granted AND mode='ExclusiveLock' AND classid::bigint=((k.h>>32)&4294967295) "
      "AND objid::bigint=(k.h&4294967295) AND database=(SELECT oid FROM pg_database WHERE datname=current_database()))=1 "
      "FROM pg_locks CROSS JOIN k WHERE pid=pg_backend_pid() AND locktype='advisory'";
    return scalar(a,sql,1,(const char *const[]){a->slot_key},end,cancel,ok);
}
static db_outcome cooldown(vr_remote_asr_admission *a,int64_t end,const atomic_bool *c,bool *open){
    static const char sql[]="SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'not_before')='number' THEN "
      "(value_json->>'not_before')::double precision-EXTRACT(EPOCH FROM clock_timestamp())::double precision ELSE 0 END "
      "FROM public.app_settings WHERE key='runtime.asr.groq.cooldown'),0)<=0";
    return scalar(a,sql,0,NULL,end,c,open);
}
static bool cooldown_publish(vr_remote_asr_admission *a,uint64_t delay,int64_t end,const atomic_bool *c){
    char ms[32];int n=snprintf(ms,sizeof(ms),"%llu",(unsigned long long)delay);if(n<0||(size_t)n>=sizeof(ms))return false;
    /* Prior row is locked first, in the same autocommit statement. If a
     * concurrently inserted absent row wins the conflict, expected version
     * cannot be proved and the returned tuple is held, not treated as ACK. */
    static const char sql[]=
      "WITH wanted AS MATERIALIZED (SELECT EXTRACT(EPOCH FROM clock_timestamp())::double precision+$1::double precision/1000.0 AS until),"
      "prior AS MATERIALIZED (SELECT COALESCE((value_json->>'not_before')::double precision,0) AS before,version::bigint AS version "
      "FROM public.app_settings WHERE key='runtime.asr.groq.cooldown' FOR UPDATE),"
      "bounds AS MATERIALIZED (SELECT until,COALESCE((SELECT before FROM prior),0) AS before,"
      "COALESCE((SELECT version FROM prior),0) AS version FROM wanted),"
      "written AS (INSERT INTO public.app_settings(key,value_json,version) SELECT 'runtime.asr.groq.cooldown',"
      "jsonb_build_object('not_before',bounds.until),1 FROM bounds "
      "ON CONFLICT(key) DO UPDATE SET value_json=jsonb_build_object('not_before',GREATEST(COALESCE((app_settings.value_json->>'not_before')::double precision,0),"
      "(EXCLUDED.value_json->>'not_before')::double precision)),version=app_settings.version+1,updated_at=now() RETURNING key,value_json,version)"
      " SELECT CASE WHEN written.key='runtime.asr.groq.cooldown' AND jsonb_typeof(written.value_json->'not_before')='number' "
      "AND (written.value_json->>'not_before')::double precision=GREATEST(bounds.until,bounds.before) "
      "AND (written.value_json->>'not_before')::double precision BETWEEN 0 AND 1e15 "
      "AND written.version::bigint=bounds.version+1 AND written.version>0 THEN ((written.value_json->>'not_before')::double precision)::text END,"
      "written.version::text FROM written CROSS JOIN bounds";
    PGresult *r=NULL;db_outcome rc=query(a,sql,1,(const char *const[]){ms},sublimit(end,5000U),c,&r);
    char until[64]={0},version[32]={0};bool exact=false;
    if(rc==DB_OK&&PQntuples(r)==1&&PQnfields(r)==2&&!PQgetisnull(r,0,0)&&!PQgetisnull(r,0,1)){
        int u=PQgetlength(r,0,0),v=PQgetlength(r,0,1);
        if(u>0&&(size_t)u<sizeof(until)&&v>0&&(size_t)v<sizeof(version)&&
           !memchr(PQgetvalue(r,0,0),0,(size_t)u)&&!memchr(PQgetvalue(r,0,1),0,(size_t)v)){
            memcpy(until,PQgetvalue(r,0,0),(size_t)u);memcpy(version,PQgetvalue(r,0,1),(size_t)v);
            exact=decimal(version,sizeof(version)-1U);
        }
    }
    if(r)PQclear(r);if(!exact)return false;
    /* Read back after the complete autocommit ACK: detects trigger-modified
     * state / vanished row. Concurrent legitimate MAX update may advance
     * both; never accept a regressed absolute deadline or version. */
    static const char verify[]="SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json->'not_before')='number' THEN "
      "(value_json->>'not_before')::double precision >= $1::double precision AND version::bigint >= $2::bigint "
      "ELSE false END FROM public.app_settings WHERE key='runtime.asr.groq.cooldown'),false)";
    bool confirmed=false;
    return scalar(a,verify,2,(const char *const[]){until,version},end,c,&confirmed)==DB_OK&&confirmed;
}
static vr_remote_asr_disposition poison(vr_remote_asr_admission *a,vr_error *e){
    a->poisoned=true;vr_error_set(e,VR_ERROR_UNAVAILABLE,"remote ASR admission ownership uncertain");return VR_REMOTE_ASR_UNCERTAIN;
}
static bool unlock(vr_remote_asr_admission *a,int64_t end,const atomic_bool *cancel){
    if(!a->locked)return true;bool proof=false,yes=false,none=false;
    if(lock_proof(a,end,cancel,&proof)!=DB_OK||!proof||
       scalar(a,"SELECT pg_advisory_unlock(hashtextextended($1::text,0))",1,(const char*const[]){a->slot_key},end,cancel,&yes)!=DB_OK||!yes||
       scalar(a,"SELECT NOT EXISTS(SELECT 1 FROM pg_locks WHERE pid=pg_backend_pid() AND locktype='advisory')",0,NULL,end,cancel,&none)!=DB_OK||!none)return false;
    a->locked=false;a->slot_key[0]=0;return true;
}
static bool sleep_until(int64_t end,const atomic_bool *cancel){
    while(live(end,cancel)){
        int64_t n=now_ms();if(n<0)return false;int64_t ms=end-n;if(ms<=0)break;if(ms>100)ms=100;
        struct timespec t={.tv_sec=0,.tv_nsec=(long)ms*1000000L};if(nanosleep(&t,NULL)&&errno!=EINTR)return false;
    }
    return (!cancel||!atomic_load(cancel))&&now_ms()>=end;
}
static const char *prefix(vr_remote_asr_kind k){
    return k==VR_REMOTE_ASR_EXTERNAL?"videoroll:asr:external-whisper:":k==VR_REMOTE_ASR_GROQ?"videoroll:asr:groq-whisper:":"videoroll:asr:cloudflare:";
}
static bool current(vr_remote_asr_admission *a,int64_t end,const atomic_bool *c,bool *is_current){
    bool proof=false;return lock_proof(a,end,c,&proof)==DB_OK&&proof&&lease(a,end,c,is_current)==DB_OK;
}
static vr_remote_asr_disposition acquire_slot(vr_remote_asr_admission *a,const atomic_bool *c,vr_error *e){
    if(a->locked){bool ok=false;if(!current(a,a->deadline,c,&ok))return poison(a,e);
        if(!ok){if(!unlock(a,a->deadline,c))return poison(a,e);close_no_lock(a);a->terminal=true;return VR_REMOTE_ASR_STALE;}
        return VR_REMOTE_ASR_ATTEMPT;}
    vr_remote_asr_kind kind=a->owner->kind;
    unsigned wait=kind==VR_REMOTE_ASR_EXTERNAL?3600U:kind==VR_REMOTE_ASR_CLOUDFLARE?120U:a->owner->groq_wait_seconds;
    int64_t end=sublimit(a->deadline,wait*1000U);unsigned delay=250U;
    while(live(end,c)){
        if(!connect_session(a,end,c))return held(e);
        bool okay=false;
        if(lease(a,end,c,&okay)!=DB_OK){close_no_lock(a);return held(e);}
        if(!okay){close_no_lock(a);a->terminal=true;return VR_REMOTE_ASR_STALE;}
        bool open=true;
        if(kind==VR_REMOTE_ASR_GROQ&&cooldown(a,end,c,&open)!=DB_OK){close_no_lock(a);return held(e);}
        if(open){
            for(int32_t i=0;i<a->owner->cap;++i){
                int n=snprintf(a->slot_key,sizeof(a->slot_key),"%s%d",prefix(kind),i);
                if(n<0||(size_t)n>=sizeof(a->slot_key)){close_no_lock(a);return held(e);}
                bool yes=false;db_outcome rc=scalar(a,"SELECT pg_try_advisory_lock(hashtextextended($1::text,0))",1,
                    (const char *const[]){a->slot_key},end,c,&yes);
                /* Even a rejected or interrupted lock statement can have
                 * acquired a session lock before its final response. */
                if(rc!=DB_OK)return poison(a,e);
                if(yes){a->locked=true;break;}
                a->slot_key[0]=0;
            }
        }
        if(a->locked){
            bool current_lease=false;if(!current(a,end,c,&current_lease))return poison(a,e);
            if(kind==VR_REMOTE_ASR_GROQ&&cooldown(a,end,c,&open)!=DB_OK)return poison(a,e);
            if(current_lease&&open)return VR_REMOTE_ASR_ATTEMPT;
            if(!unlock(a,end,c))return poison(a,e);
            if(!current_lease){close_no_lock(a);a->terminal=true;return VR_REMOTE_ASR_STALE;}
        }
        close_no_lock(a);int64_t wake=sublimit(end,delay);if(!sleep_until(wake,c))return held(e);
        if(delay<1000U)delay=delay*2U>1000U?1000U:delay*2U;
    }
    return held(e);
}
static uint64_t groq_delay(unsigned attempt,const vr_remote_asr_observation *o){
    double seconds=o->has_retry_after&&isfinite(o->retry_after)&&o->retry_after>=0?o->retry_after:3.0*(double)(1U<<(attempt>4U?4U:attempt));
    seconds=seconds<.5?.5:seconds>45.?45.:seconds;return (uint64_t)ceil(seconds*1000.);
}
static bool groq_retry(const vr_remote_asr_observation *o){
    unsigned s=o->status;return (o->has_status&&(s==408||s==409||s==425||s==429||(s>=500&&s<=599)))||
        o->outcome==OBS_CONNECT||o->outcome==OBS_TIMEOUT||o->outcome==OBS_REQUEST||o->outcome==OBS_BODY;
}
static vr_remote_asr_disposition wait_retry(vr_remote_asr_admission *a,uint64_t ms,const atomic_bool *c){
    int64_t end=sublimit(a->deadline,(unsigned)ms);if(!end)return VR_REMOTE_ASR_HELD;
    while(live(end,c)){
        bool ok=false;
        if(a->locked){if(!current(a,a->deadline,c,&ok))return VR_REMOTE_ASR_UNCERTAIN;}
        else if(lease(a,a->deadline,c,&ok)!=DB_OK)return VR_REMOTE_ASR_HELD;
        if(!ok)return VR_REMOTE_ASR_STALE;
        int64_t tick=sublimit(end,1000U);if(!sleep_until(tick,c))return VR_REMOTE_ASR_HELD;
    }
    return live(a->deadline,c)?VR_REMOTE_ASR_RETRY:VR_REMOTE_ASR_HELD;
}
#endif
vr_remote_asr_disposition vr_remote_asr_admission_create(vr_remote_asr_owner *owner,vr_remote_asr_kind kind,
    int64_t deadline,const atomic_bool *cancel,vr_remote_asr_admission **out,vr_error *e){
    if(!authority()||!e||!out||*out)return held(e);
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    if(!owner_ok(owner,kind)||!live(deadline,cancel))return held(e);
    bool fresh=false;
    /* This grant can create at most one controller, including allocation
     * failure, interrupted admission or retained unknown. No reset path. */
    if(!atomic_compare_exchange_strong(&owner->consumed,&fresh,true)||!clean_pg_environment())return held(e);
    vr_remote_asr_admission *a=calloc(1,sizeof(*a));if(!a)return held(e);
    a->owner=owner;a->thread=pthread_self();a->deadline=deadline;a->extended=kind==VR_REMOTE_ASR_EXTERNAL;
    int n=snprintf(a->socket_path,sizeof(a->socket_path),"%s/.s.PGSQL.%s",owner->unix_dir,owner->port);
    if(n<0||(size_t)n>=sizeof(a->socket_path)){free(a);return held(e);}
    *out=a;return VR_REMOTE_ASR_READY;
#else
    (void)owner;(void)kind;(void)deadline;(void)cancel;return held(e);
#endif
}
vr_remote_asr_disposition vr_remote_asr_attempt_begin(vr_remote_asr_admission *a,const atomic_bool *c,
    vr_remote_asr_attempt *out,vr_error *e){
    if(!authority()||!e||!out||out->sequence||out->timeout_ms||out->extended_external_fields)return held(e);
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    if(!thread_owner(a))return held(e);
    if(a->poisoned)return VR_REMOTE_ASR_UNCERTAIN;
    if(a->terminal||a->running)return held(e);
    vr_remote_asr_kind k=a->owner->kind;
    unsigned cap=k==VR_REMOTE_ASR_EXTERNAL?4U:k==VR_REMOTE_ASR_GROQ?5U:1U;
    if(a->phase_attempts>=cap||a->sequence==UINT64_MAX)return held(e);
    uint64_t timeout=k==VR_REMOTE_ASR_EXTERNAL?600000U:180000U;
    int64_t now=now_ms();if(now<0||a->deadline<=now||(uint64_t)(a->deadline-now)<timeout+5000U){
        if(a->locked&&(now<0||!unlock(a,now+5000,NULL)))return poison(a,e);
        close_no_lock(a);a->terminal=true;return held(e);
    }
    vr_remote_asr_disposition rc=acquire_slot(a,c,e);
    if(rc!=VR_REMOTE_ASR_ATTEMPT){if(rc!=VR_REMOTE_ASR_UNCERTAIN)a->terminal=true;return rc;}
    now=now_ms();
    if(now<0||!live(a->deadline,c)||(uint64_t)(a->deadline-now)<timeout+5000U){
        /* No request admitted yet: bounded cleanup of known exact slot. */
        int64_t clean=now<0?0:now+5000;
        if(!unlock(a,clean,NULL))return poison(a,e);
        close_no_lock(a);a->terminal=true;return held(e);
    }
    ++a->phase_attempts;++a->sequence;a->running=true;
    a->attempt_end=now+(int64_t)timeout;a->next_heartbeat=now+10000;
    *out=(vr_remote_asr_attempt){.sequence=a->sequence,.timeout_ms=timeout,.extended_external_fields=a->extended};
    return VR_REMOTE_ASR_ATTEMPT;
#else
    (void)a;(void)c;return held(e);
#endif
}
vr_remote_asr_disposition vr_remote_asr_attempt_heartbeat(vr_remote_asr_admission *a,uint64_t seq,
    const atomic_bool *c,vr_error *e){
    if(!authority()||!e)return held(e);
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    if(!thread_owner(a))return held(e);
    if(a->poisoned)return VR_REMOTE_ASR_UNCERTAIN;
    if(!a->running)return held(e);
    int64_t now=now_ms();if(seq!=a->sequence||now<0||!live(a->attempt_end,c))return poison(a,e);
    if(now<a->next_heartbeat)return VR_REMOTE_ASR_ATTEMPT;
    bool same_lease=false;
    if(!current(a,a->attempt_end,c,&same_lease)||!same_lease)return poison(a,e);
    now=now_ms();if(now<0||now>=a->attempt_end)return poison(a,e);
    a->next_heartbeat=now+10000;return VR_REMOTE_ASR_ATTEMPT;
#else
    (void)a;(void)seq;(void)c;return held(e);
#endif
}
vr_remote_asr_disposition vr_remote_asr_attempt_finish(vr_remote_asr_admission *a,const vr_remote_asr_observation *o,
    const atomic_bool *c,vr_error *e){
    if(!authority()||!e)return held(e);
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    if(!thread_owner(a))return held(e);
    if(a->poisoned)return VR_REMOTE_ASR_UNCERTAIN;
    if(!a->running)return held(e);
    if(!o||o->marker!=&observation_marker||o->owner!=a||o->sequence!=a->sequence||
       !o->quiesced||!o->usage_attempted||o->outcome<OBS_OK||o->outcome>=OBS_UNKNOWN||
       (o->has_status&&(o->status<100U||o->status>599U))||
       (o->outcome==OBS_OK&&(!o->has_status||o->status<200U||o->status>=300U))||
       (o->outcome==OBS_HTTP&&(!o->has_status||o->status<300U))||
       (o->outcome==OBS_CONNECT&&o->has_status))return poison(a,e);
    a->running=false; /* exact owned wire proof says transport is quiesced */
    int64_t now=now_ms();if(now<0)return poison(a,e);
    int64_t clean=now+5000;bool proof=false;
    if(lock_proof(a,clean,NULL,&proof)!=DB_OK||!proof)return poison(a,e);
    bool success=o->outcome==OBS_OK,retry=false;uint64_t delay=0;
    vr_remote_asr_kind k=a->owner->kind;
    if(k==VR_REMOTE_ASR_GROQ){
        delay=groq_delay(a->phase_attempts-1U,o);
        /* Publish observed 429 before release, including the last attempt
         * and late cancellation. Unknown autocommit => retain exact slot. */
        if(o->has_status&&o->status==429U&&!cooldown_publish(a,delay,clean,NULL))return poison(a,e);
        retry=!success&&a->phase_attempts<5U&&groq_retry(o);
    }else if(k==VR_REMOTE_ASR_EXTERNAL&&!success){
        if(a->extended&&o->outcome==OBS_HTTP&&o->has_status&&(o->status==400U||o->status==422U)){
            a->extended=false;a->phase_attempts=0;retry=true;
        }else if(o->outcome==OBS_CONNECT&&a->phase_attempts<4U){
            delay=500U*(UINT64_C(1)<<(a->phase_attempts-1U));retry=true;
        }
    }
    if(!live(a->deadline,c))retry=false;
    /* External keeps the same session slot across known retry. Groq and
     * Cloudflare release before checking lease / optionally waiting. */
    if(k!=VR_REMOTE_ASR_EXTERNAL||!retry){if(!unlock(a,clean,NULL))return poison(a,e);}
    bool same_lease=false;
    if(lease(a,clean,NULL,&same_lease)!=DB_OK){
        if(a->locked)return poison(a,e);
        close_no_lock(a);a->terminal=true;return held(e);
    }
    if(!same_lease||!live(a->deadline,c)){
        if(a->locked&&!unlock(a,clean,NULL))return poison(a,e);
        close_no_lock(a);a->terminal=true;return !same_lease?VR_REMOTE_ASR_STALE:VR_REMOTE_ASR_HELD;
    }
    if(retry){
        vr_remote_asr_disposition waited=delay?wait_retry(a,delay,c):VR_REMOTE_ASR_RETRY;
        if(waited!=VR_REMOTE_ASR_RETRY){
            /* Interrupted pending query on locked session cannot be
             * followed by another command; known stale/cancel cleanup
             * only after exact proved release of a quiesced transport. */
            if(waited==VR_REMOTE_ASR_UNCERTAIN)return poison(a,e);
            now=now_ms();if(a->locked&&(now<0||!unlock(a,now+5000,NULL)))return poison(a,e);
            close_no_lock(a);a->terminal=true;return waited;
        }
        if(!a->locked)close_no_lock(a);
        return VR_REMOTE_ASR_RETRY;
    }
    close_no_lock(a);a->terminal=true;
    return success?VR_REMOTE_ASR_RESPONSE:VR_REMOTE_ASR_FAILED;
#else
    (void)a;(void)o;(void)c;return held(e);
#endif
}
bool vr_remote_asr_admission_close(vr_remote_asr_admission **owned,vr_error *e){
    if(!authority()||!e||!owned||!*owned){(void)held(e);return false;}
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    vr_remote_asr_admission *a=*owned;if(!thread_owner(a)||a->poisoned)return false;
    if(a->running){(void)poison(a,e);return false;}
    int64_t n=now_ms();if(a->locked&&(n<0||!unlock(a,n+5000,NULL))){(void)poison(a,e);return false;}
    close_no_lock(a);free(a);*owned=NULL;return true;
#else
    (void)owned;return false;
#endif
}

/* B198 actual source wire join. Separate unminted chunk owner tied to
 * this exact admission controller; no endpoint/media/key in public API. */
#include "remote_asr_wire_private.h"
#include "videoroll/model_usage.h"
#include "remote_asr_normalize.inc"
static bool wire_join_authority(void){return false;}
void vr_remote_asr_wire_result_clear(vr_remote_asr_wire_result *r){
    if(!r||r->retained||r->ownership_uncertain)return;
    norm_free(r->normalized);norm_free(r->cached_window);yyjson_doc_free(r->provider_value);*r=(vr_remote_asr_wire_result){0};
}
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE) && VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE == 1 && \
    defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
static unsigned char wire_owner_marker;
static bool exact_usage_owner(vr_remote_asr_admission *a,const vr_remote_asr_wire_owner *o){
    return thread_owner(a)&&!a->poisoned&&a->owner&&a->owner->marker==&owner_marker&&
        atomic_load(&a->owner->consumed)&&a->owner->immutable_config_epoch&&a->owner->immutable_process_environment&&
        a->owner->original_worker_pid==getpid()&&o&&o->marker==&wire_owner_marker&&
        o->admission==a&&o->lease_owner==a->owner&&o->kind==a->owner->kind&&
        o->usage_pool&&o->usage_pool==a->owner->original_usage_pool&&
        o->usage_lane&&o->usage_lane==a->owner->original_usage_lane;
}
static bool wire_owner_ok(vr_remote_asr_admission *a,const vr_remote_asr_wire_owner *o){
    return thread_owner(a)&&!a->poisoned&&!a->terminal&&!a->running&&a->sequence==0&&o&&o->marker==&wire_owner_marker&&
        o->admission==a&&o->lease_owner==a->owner&&o->kind==a->owner->kind&&o->selected_config&&o->credential_scope&&
        o->immutable_media_owner&&exact_usage_owner(a,o);
}
static const char *wire_operation(vr_remote_asr_kind kind){
    return kind==VR_REMOTE_ASR_EXTERNAL?"asr_external_whisper":kind==VR_REMOTE_ASR_GROQ?"asr_groq":"asr_cloudflare";
}
static bool usage_attempt(vr_remote_asr_admission *a,const vr_remote_asr_wire_owner *o,const vr_model_result *model){
    /* Wire is already known quiesced. Usage is best-effort even if lease
     * expired now, but must use the exact registered original DB pool and
     * task. No fabricated attempted flag if the helper was not invoked. */
    if(!exact_usage_owner(a,o)||!a->running||!a->locked||a->terminal||a->wire_claimed_sequence!=a->sequence)return false;
    int64_t now=now_ms();if(now<0)return false;int64_t end=now+5000;
    while(live(end,NULL)){
        int rc=pthread_mutex_trylock(o->usage_lane);
        if(!rc){
            if(!exact_usage_owner(a,o)||!a->running||!a->locked||a->terminal||a->wire_claimed_sequence!=a->sequence){
                /* Do not run lease-loop / usage callbacks on unknown ownership.
                 * Retain acquired lane if the original owner cannot be proved. */
                return false;
            }
            vr_error ignored={0};
            (void)vr_model_usage_record(a->owner->original_usage_pool,o->endpoint,o->model,wire_operation(o->kind),a->owner->lease.task_id,model,&ignored);
            return pthread_mutex_unlock(o->usage_lane)==0;
        }
        if(rc!=EBUSY)return false;
        struct timespec delay={.tv_nsec=20000000L};(void)nanosleep(&delay,NULL);
    }
    return false;
}
static observation_kind observed_kind(vr_wire_class type){
    switch(type){
        case VR_WIRE_OK:return OBS_OK;case VR_WIRE_HTTP:return OBS_HTTP;case VR_WIRE_CONNECT:return OBS_CONNECT;
        case VR_WIRE_TIMEOUT:return OBS_TIMEOUT;case VR_WIRE_REQUEST:return OBS_REQUEST;case VR_WIRE_BODY:return OBS_BODY;
        case VR_WIRE_OTHER:return OBS_OTHER;default:return OBS_UNKNOWN;
    }
}
#endif
bool vr_remote_asr_wire_claim(vr_remote_asr_admission *a,const vr_remote_asr_wire_owner *o,
    const vr_remote_asr_attempt *permit,int64_t deadline){
    if(!authority()||!wire_join_authority())return false;
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE) && VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE == 1 && \
    defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    if(!thread_owner(a)||a->poisoned||a->terminal||!a->running||!a->locked||!o||o->marker!=&wire_owner_marker||
       o->admission!=a||o->lease_owner!=a->owner||o->kind!=a->owner->kind||!atomic_load(&o->consumed)||
       !o->selected_config||!o->credential_scope||!o->immutable_media_owner||!exact_usage_owner(a,o)||
       !permit||permit->sequence!=a->sequence||!permit->sequence||a->wire_claimed_sequence>=permit->sequence||
       permit->extended_external_fields!=a->extended||deadline!=a->attempt_end||
       permit->timeout_ms!=(o->kind==VR_REMOTE_ASR_EXTERNAL?600000U:180000U))return false;
    /* One actual stream claim per admitted attempt; no remint or replay. */
    a->wire_claimed_sequence=permit->sequence;return true;
#else
    (void)a;(void)o;(void)permit;(void)deadline;return false;
#endif
}
void vr_remote_asr_wire_run(vr_remote_asr_admission *a,vr_remote_asr_wire_owner *o,const atomic_bool *c,
    vr_remote_asr_wire_result *out,vr_error *e){
    if(!out||out->retained||out->provider_value||out->normalized||out->cached_window||out->ownership_uncertain||out->disposition!=VR_REMOTE_ASR_HELD)return;
    if(!authority()||!wire_join_authority()||!e){(void)held(e);return;}
#if defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE) && VR_WITH_UNQUALIFIED_REMOTE_ASR_WIRE == 1 && \
    defined(VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION) && VR_WITH_UNQUALIFIED_REMOTE_ASR_ADMISSION == 1
    if(!wire_owner_ok(a,o)){(void)held(e);return;}
    bool fresh=false;if(!atomic_compare_exchange_strong(&o->consumed,&fresh,true)){(void)held(e);return;}
    /* Actual cache probe precedes provider admission/slot/usage. The only
     * cache outcome permitted to continue in this slice is proven absent. */
    if(cache_authority()){
        o->checkpoint_cache_miss_owned=false;
        vr_remote_asr_normalized *cache=cache_probe(a,o,c);
        if(!cache){a->terminal=true;return;}
        if(cache->cache_state==CACHE_ABSENT){
            o->checkpoint_cache_miss_owned=true;norm_free(cache);
        }else{
            out->cached_window=cache;a->terminal=true;
            if(cache->cache_state==CACHE_UNCERTAIN){out->ownership_uncertain=true;out->disposition=poison(a,e);}
            else if(cache->cache_state==CACHE_RESTORED){
                if(global_authority())cache->global_state=global_consume(a,o,cache,c);
                out->disposition=VR_REMOTE_ASR_CACHED_WINDOW;
            }
            else out->disposition=VR_REMOTE_ASR_HELD;
            return;
        }
    }
    for(;;){
        vr_remote_asr_attempt permit={0};vr_remote_asr_disposition admitted=vr_remote_asr_attempt_begin(a,c,&permit,e);
        if(admitted!=VR_REMOTE_ASR_ATTEMPT){out->disposition=admitted;out->ownership_uncertain=admitted==VR_REMOTE_ASR_UNCERTAIN;return;}
        vr_remote_asr_stream_result r={0};vr_remote_asr_stream_attempt(a,o,&permit,a->attempt_end,c,&r,e);
        if(r.uncertain||r.retained||!r.quiesced){
            yyjson_doc_free(r.model.envelope);out->retained=r.retained;out->ownership_uncertain=true;out->disposition=poison(a,e);return;
        }
        if(!r.attempted){
            /* Internal transport proves no request reached its dispatch.
             * No fake usage receipt or retry; release only exact slot. */
            yyjson_doc_free(r.model.envelope);a->running=false;
            int64_t now=now_ms();if(now<0||!unlock(a,now+5000,NULL)){out->ownership_uncertain=true;out->disposition=poison(a,e);return;}
            close_no_lock(a);a->terminal=true;out->disposition=VR_REMOTE_ASR_HELD;return;
        }
        if(r.classification==VR_WIRE_UNKNOWN||!usage_attempt(a,o,&r.model)){
            yyjson_doc_free(r.model.envelope);out->ownership_uncertain=true;out->disposition=poison(a,e);return;
        }
        vr_remote_asr_observation observed={.marker=&observation_marker,.owner=a,.sequence=permit.sequence,
            .outcome=observed_kind(r.classification),.quiesced=true,.usage_attempted=true,
            .has_status=r.model.status>=100&&r.model.status<=599,.status=(unsigned)r.model.status,
            .has_retry_after=r.model.has_retry_after,.retry_after=r.model.retry_after};
        vr_remote_asr_disposition disposition=vr_remote_asr_attempt_finish(a,&observed,c,e);
        if(disposition==VR_REMOTE_ASR_RESPONSE){
            if(r.model.outcome!=VR_MODEL_SUCCESS||!r.model.envelope){yyjson_doc_free(r.model.envelope);out->ownership_uncertain=true;out->disposition=poison(a,e);return;}
            /* Mint exactly once only from the confirmed, quiesced, usage-
             * recorded actual response. No public Value-to-result path. */
            if(norm_authority()){
                norm_receipt receipt={.admission=a,.owner=o,.doc=r.model.envelope,.sequence=permit.sequence,
                    .timing_lexical=r.timing_lexical,.cancel=c};
                out->normalized=norm_consume(&receipt);
                if(out->normalized&&out->normalized->checkpoint_state==CHECKPOINT_UNCERTAIN){
                    out->provider_value=r.model.envelope;out->ownership_uncertain=true;
                    out->disposition=poison(a,e);return;
                }
                if(out->normalized&&global_authority()&&out->normalized->checkpoint_state==CHECKPOINT_COMMITTED)
                    out->normalized->global_state=global_consume(a,o,out->normalized,c);
            }
            out->provider_value=r.model.envelope;out->disposition=disposition;return;
        }
        yyjson_doc_free(r.model.envelope);
        if(disposition==VR_REMOTE_ASR_RETRY)continue;
        out->disposition=disposition;out->ownership_uncertain=disposition==VR_REMOTE_ASR_UNCERTAIN;return;
    }
#else
    (void)a;(void)o;(void)c;
#endif
}
