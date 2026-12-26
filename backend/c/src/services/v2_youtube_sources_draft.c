#define _GNU_SOURCE
#include "videoroll/v2_youtube_sources_draft.h"
#include "videoroll/agent_verification.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define QUERY_MAX 8192U
#define FRAME_MAX (4U*1024U*1024U)
struct vr_v2_youtube_read_owner {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],decoded_id[64],source_id[37];
    bool authenticated,private_db,private_namespaces,exclusive_db,detail,query_present,consumed,tainted;
    bool read_close_uncertain;size_t query_len;unsigned char query[QUERY_MAX];
};
static vr_v2_youtube_read_owner *registered=NULL;
static bool authority(const vr_v2_youtube_read_owner *a,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_V2_YOUTUBE_READ) && VR_ENABLE_QUALIFIED_V2_YOUTUBE_READ == 1
    struct stat m,n;
    return a&&a==registered&&!a->tainted&&a->db==db&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
       a->authenticated&&a->private_db&&a->private_namespaces&&a->exclusive_db&&
       memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&
       memchr(a->decoded_id,0,sizeof(a->decoded_id))&&memchr(a->source_id,0,sizeof(a->source_id))&&a->query_len<=QUERY_MAX&&
       !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)registered;return false;
#endif
}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);return status;
}
static bool request_matches(const vr_v2_youtube_read_owner *a,bool detail,const char *id,const unsigned char *q,size_t n){
    if(a->detail!=detail||a->query_present!=(q!=NULL)||n!=a->query_len||
       n>QUERY_MAX||(!q&&n)||(n&&memcmp(q,a->query,n)))return false;
    if(detail)return id&&strnlen(id,sizeof(a->decoded_id))<sizeof(a->decoded_id)&&!strcmp(id,a->decoded_id);
    return !id&&!a->decoded_id[0]&&!a->source_id[0];
}
static bool uuid(const char *s,char out[37]){
    if(!s)return false;size_t n=strnlen(s,64U);if(n==64U)return false;
    /* Uuid's accepted urn literal is lowercase; broader case aliases are
     * deliberately held at the extractor until Rust crate wire evidence. */
    if(n==45U&&memcmp(s,"urn:uuid:",9))return false;
    unsigned char id[16];static const char hex[]="0123456789abcdef";
    if(!vr_agent_uuid_parse(s,n,id))return false;
    size_t at=0;for(size_t i=0;i<16U;i++){if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';out[at++]=hex[id[i]>>4U];out[at++]=hex[id[i]&15U];}
    out[at]=0;return true;
}
static int hexval(unsigned char c){
    if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;
}
/* form_urlencoded '+' and percent decoding; malformed percent stays literal.
 * Unknown keys are ignored, including non-UTF8 replacements that cannot equal
 * ASCII "limit". A recognized value must be exactly Rust's signed i64. */
static size_t decode(const unsigned char *raw,size_t n,unsigned char *out){
    size_t k=0;for(size_t i=0;i<n;i++){
        unsigned char c=raw[i];if(c=='+')c=' ';
        else if(c=='%'&&n-i>=3U){int a=hexval(raw[i+1]),b=hexval(raw[i+2]);if(a>=0&&b>=0){c=(unsigned char)((a<<4)|b);i+=2;}}
        out[k++]=c;
    }return k;
}
static bool i64_limit(const unsigned char *s,size_t n,int64_t *out){
    if(!n)return false;
    bool neg=s[0]=='-';size_t i=(neg||s[0]=='+')?1U:0U;if(i==n)return false;
    uint64_t k=0,cap=neg?(uint64_t)INT64_MAX+1U:(uint64_t)INT64_MAX;
    for(;i<n;i++){if(s[i]<'0'||s[i]>'9')return false;unsigned d=(unsigned)(s[i]-'0');if(k>(cap-d)/10U)return false;k=k*10U+d;}
    if(neg)*out=k==((uint64_t)INT64_MAX+1U)?INT64_MIN:-(int64_t)k;else *out=(int64_t)k;
    return true;
}
static bool limit_query(const unsigned char *query,size_t n,int64_t *out){
    if(n>QUERY_MAX||(!query&&n))return false;
    *out=100;bool present=false;unsigned char decoded[QUERY_MAX];
    for(size_t at=0;at<n;){
        size_t end=at;while(end<n&&query[end]!='&')++end;
        size_t eq=at;while(eq<end&&query[eq]!='=')++eq;
        size_t key=decode(query+at,eq-at,decoded);
        if(key==5U&&!memcmp(decoded,"limit",5U)){
            if(present)return false;present=true;
            size_t start=eq<end?eq+1U:eq,value=decode(query+start,end-start,decoded);
            if(!i64_limit(decoded,value,out))return false;
        }
        at=end<n?end+1U:end;
    }
    if(*out<1)*out=1;if(*out>200)*out=200;return true;
}
/* Exact 13 Source members. created_at is a list ordering column only; no
 * inherited V1 history, proof URL, lease, timestamps or counters. */
#define FIELDS "id,source_type::text AS source_type,source_id,source_url,display_name,license::text AS license,enabled,scan_interval_minutes,scan_limit,auto_process,last_scan_discovered_count,last_scan_created_count,last_scan_error,created_at"
#define REQUIRED "id IS NOT NULL AND source_type IS NOT NULL AND source_id IS NOT NULL AND license IS NOT NULL AND enabled IS NOT NULL AND scan_interval_minutes IS NOT NULL AND scan_limit IS NOT NULL AND auto_process IS NOT NULL AND last_scan_discovered_count IS NOT NULL AND last_scan_created_count IS NOT NULL"
#define STRING(field) "pg_typeof(" field ") IN ('text'::regtype,'character varying'::regtype)"
#define INTEGER(field) "pg_typeof(" field ")='integer'::regtype"
#define BOOLEAN(field) "pg_typeof(" field ")='boolean'::regtype"
#define TYPED "pg_typeof(id)='uuid'::regtype AND " STRING("source_type") " AND " STRING("source_id") " AND " STRING("source_url") " AND " STRING("display_name") " AND " STRING("license") " AND " STRING("last_scan_error") " AND " BOOLEAN("enabled") " AND " BOOLEAN("auto_process") " AND " INTEGER("scan_interval_minutes") " AND " INTEGER("scan_limit") " AND " INTEGER("last_scan_discovered_count") " AND " INTEGER("last_scan_created_count")
#define BUILD "jsonb_build_object('id',id,'source_type',source_type,'source_id',source_id,'source_url',source_url,'display_name',display_name,'license',license,'enabled',enabled,'scan_interval_minutes',scan_interval_minutes,'scan_limit',scan_limit,'auto_process',auto_process,'last_scan_discovered_count',last_scan_discovered_count,'last_scan_created_count',last_scan_created_count,'last_scan_error',last_scan_error)"
#define PROJECT " projected AS MATERIALIZED (SELECT created_at,CASE WHEN " REQUIRED " AND " TYPED " THEN " BUILD " END AS value FROM selected)"
static const char list_sql[]="WITH selected AS MATERIALIZED (SELECT " FIELDS " FROM youtube_sources ORDER BY created_at DESC LIMIT $1::bigint)," PROJECT
    " SELECT count(*)::text,COALESCE(bool_and(value IS NOT NULL),true),CASE WHEN COALESCE(bool_and(value IS NOT NULL AND octet_length(value::text)<=65536),true)"
    " AND COALESCE(sum(octet_length(value::text)),0)+count(*)*2+2<=4194304 THEN COALESCE(jsonb_agg(value ORDER BY created_at DESC),'[]'::jsonb)::text END FROM projected";
static const char detail_sql[]="WITH selected AS MATERIALIZED (SELECT " FIELDS " FROM youtube_sources WHERE id=$1::uuid)," PROJECT
    " SELECT count(*)::text,COALESCE(bool_and(value IS NOT NULL),true),CASE WHEN count(*)=1 AND COALESCE(bool_and(value IS NOT NULL AND octet_length(value::text)<=65536),true)"
    " THEN (SELECT value::text FROM projected) END FROM projected";
const char *vr_v2_youtube_source_detail_projection_sql(void){return detail_sql;}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_v2_youtube_read_owner *a,vr_error *e){
    vr_db_result *r=NULL;const char *p[]={a->system_id,a->marker};
    bool ok=vr_db_transaction_query(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b233.synthetic.youtube.sources' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,p,&r,e);
    const char *truth=ok&&vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    ok=truth&&!strcmp(truth,"t");vr_db_result_free(r);return ok;
}
static bool finish(vr_db_transaction **tx,vr_v2_youtube_read_owner *a,vr_error *e){
    if(!*tx)return true;vr_db_transaction *t=*tx;*tx=NULL;vr_error old={0};if(e)old=*e;
    if(vr_db_transaction_commit(t,e)){if(e)*e=old;return true;}
    a->read_close_uncertain=true;a->tainted=true;return false;
}
int vr_v2_youtube_sources_read_draft(vr_db_pool *db,const vr_v2_youtube_read_owner *a,
    bool detail,const char *id,const unsigned char *query,size_t query_len,
    const atomic_bool *cancel,char **out,size_t *length,vr_error *e){
    if(!out||*out||!length||*length||!alive(cancel)||!authority(a,db)||a->consumed||
       !request_matches(a,detail,id,query,query_len))return fail(e,503,"YouTube source read owner not qualified");
    vr_v2_youtube_read_owner *owner=registered;owner->consumed=true;
    char source[37],bound[24];int64_t limit=100;const char *p=NULL;
    if(detail){
        if(!uuid(a->decoded_id,source))return fail(e,400,"invalid YouTube source identifier");
        if(strcmp(source,a->source_id))return fail(e,503,"YouTube source identifier not owned");
        p=source;
    }else{
        if(!limit_query(a->query,a->query_len,&limit))return fail(e,400,"invalid YouTube source limit query");
        int n=snprintf(bound,sizeof(bound),"%" PRId64,limit);if(n<=0||(size_t)n>=sizeof(bound))return fail(e,503,"YouTube source limit not qualified");
        p=bound;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *prepared=NULL;size_t n=0;int status=503;
    if(!alive(cancel)||!authority(a,db)||!vr_db_transaction_begin(db,&tx,e)||!command(tx,"SET TRANSACTION READ ONLY",0,NULL,e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",0,NULL,e)||!command(tx,"SET LOCAL search_path=public,pg_catalog",0,NULL,e)||
       !identity(tx,a,e)||!alive(cancel)||!vr_db_transaction_query(tx,detail?detail_sql:list_sql,1,&p,&r,e))goto done;
    if(vr_db_result_rows(r)!=1U||vr_db_result_columns(r)!=3U)goto done;
    const char *count=vr_db_result_value(r,0,0,NULL),*typed=vr_db_result_value(r,0,1,NULL);
    const char *raw=vr_db_result_value(r,0,2,&n);
    if(!count||!typed)goto done;
    int64_t rows=0;if(!i64_limit((const unsigned char *)count,strlen(count),&rows)||rows<0||rows>200||(!detail&&rows>limit)||(detail&&rows>1))goto done;
    if(detail&&rows==0){status=fail(e,404,"YouTube source not found");goto verified;}
    if(strcmp(typed,"t")){status=fail(e,500,"invalid YouTube source data");goto verified;}
    if(!raw||!n||n>FRAME_MAX||memchr(raw,0,n))goto done;
    prepared=malloc(n+1U);if(!prepared){status=fail(e,500,"unable to copy YouTube source data");goto verified;}
    memcpy(prepared,raw,n);prepared[n]=0;status=200;
verified:
    if(!alive(cancel)||!authority(a,db)||!identity(tx,a,e))status=503;
done:
    vr_db_result_free(r);
    if(!finish(&tx,owner,e)||!authority(a,db)||!alive(cancel))status=503;
    if(status==200){*out=prepared;*length=n;return 200;}
    free(prepared);
    return status==503?fail(e,503,"YouTube source read owner or bounds/transaction not qualified"):status;
}
