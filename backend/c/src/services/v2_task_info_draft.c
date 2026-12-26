#include "videoroll/v2_task_info_draft.h"
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MAX_TARGET 8192U
#define MAX_BODY (8U*1024U*1024U)
#define MAX_ROW (1U*1024U*1024U)
#define UTC_US(f) "to_char(" f " AT TIME ZONE 'UTC','US')"
#define UTC(f) "(to_char(" f " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')||CASE WHEN " UTC_US(f) "='000000' THEN '' WHEN right(" UTC_US(f) ",3)='000' THEN '.'||left(" UTC_US(f) ",3) ELSE '.'||" UTC_US(f) " END||'Z')"
#define YEAR(f) "extract(year FROM " f " AT TIME ZONE 'UTC')"
#define DATE_INVALID(f) "(NOT isfinite(" f ") OR " YEAR(f) ">262142)"
#define DATE_HELD(f) "(" YEAR(f) " NOT BETWEEN 1 AND 9999)"
/* Rust Database::{list_tasks,task} intentionally selects shared tasks
 * including Python-owned rows, with no ownership/source/status/visibility
 * filter and no V1 storage-root repair, metadata or related joins. */
#define TASK_FIELDS "SELECT id,source_type::text,source_url,upper(status::text) AS status,error_code,error_message,priority,created_at,updated_at FROM tasks"
#define TASK_PROJECT \
    " qualified AS MATERIALIZED (SELECT *,CASE WHEN id IS NULL OR source_type IS NULL OR status IS NULL" \
    " OR priority IS NULL OR created_at IS NULL OR updated_at IS NULL" \
    " OR " DATE_INVALID("created_at") " OR " DATE_INVALID("updated_at") " THEN 2" \
    " WHEN " DATE_HELD("created_at") " OR " DATE_HELD("updated_at") \
    " OR octet_length(source_url)>262144 OR octet_length(error_message)>262144 THEN 1 ELSE 0 END severity FROM selected)," \
    " projected AS MATERIALIZED (SELECT created_at,severity,CASE WHEN severity=0 THEN json_build_object(" \
    " 'id',id,'source_type',source_type,'source_url',source_url,'status',status,'error_code',error_code," \
    " 'error_message',error_message,'priority',priority,'created_at'," UTC("created_at") \
    " ,'updated_at'," UTC("updated_at") ")::text END AS data FROM qualified)," \
    " budget AS (SELECT GREATEST(COALESCE(max(severity),0),CASE WHEN" \
    " COALESCE(sum(octet_length(data)),0)+count(*)*2+2>8388608" \
    " OR COALESCE(max(octet_length(data)),0)>1048576 THEN 1 ELSE 0 END) AS severity FROM projected)" \
    " SELECT budget.severity::text,CASE WHEN budget.severity=0 THEN projected.data END FROM projected CROSS JOIN budget"
static const char list_sql[] =
    "WITH selected AS MATERIALIZED (" TASK_FIELDS " ORDER BY created_at DESC LIMIT $1::bigint),"
    TASK_PROJECT " ORDER BY created_at DESC";
static const char detail_sql[] =
    "WITH selected AS MATERIALIZED (" TASK_FIELDS " WHERE id=$1::uuid)," TASK_PROJECT;

/* Private shared exact detail projection; callers still need own authority. */
const char *vr_task_info_detail_projection_sql(void);
const char *vr_task_info_detail_projection_sql(void){return detail_sql;}

struct vr_v2_task_info_owner {
    vr_db_pool *db;
    /* Exact immutable origin-form GET target from qualified ingress.
     * Future issuer must independently bind method, raw bytes and auth. */
    char method[8],target[MAX_TARGET+1U];
    size_t target_length;
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,tainted;
};
static bool authority(const vr_v2_task_info_owner *o){(void)o;return false;}
static bool alive(const atomic_bool *c){return !c||!atomic_load(c);}
static bool shape(const vr_db_result *r,size_t cols,size_t max_rows){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_columns(r)==cols&&
        vr_db_result_rows(r)<=max_rows;
}
static int hex(unsigned char b){
    if(b>='0'&&b<='9')return b-'0';
    if(b>='a'&&b<='f')return b-'a'+10;
    if(b>='A'&&b<='F')return b-'A'+10;
    return -1;
}
static bool canonical_uuid(const char *s,char out[37]){
    for(size_t i=0;i<36;i++){
        bool sep=i==8||i==13||i==18||i==23;
        if(sep){if(s[i]!='-')return false;out[i]='-';}
        else{int v=hex((unsigned char)s[i]);if(v<0)return false;out[i]="0123456789abcdef"[v];}
    }
    out[36]=0;return true;
}
static bool private_name(const char name[64]){
    const char *end=memchr(name,0,64);
    if(!end||end-name<=8||memcmp(name,"vr_b223_",8))return false;
    for(const char *p=name;p<end;p++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*p))return false;
    return true;
}
static bool digits(const char *s,size_t cap){
    const char *end=memchr(s,0,cap);if(!end||end==s)return false;
    for(const char *p=s;p<end;p++)if(*p<'0'||*p>'9')return false;
    return true;
}
static bool hex64(const char s[65]){
    if(s[64])return false;
    for(size_t i=0;i<64;i++)if(!s[i]||!strchr("0123456789abcdef",s[i]))return false;
    return true;
}
/* Bounded ASCII form_urlencoded subset. Qualified percent triplets and '+'
 * decode once; non-ASCII/invalid escapes/NUL held rather than pretending
 * to model serde's lossy UTF-8 fallback. Split raw pairs before decode. */
static bool decode(const char *raw,size_t n,char *out,size_t *written){
    size_t j=0;
    for(size_t i=0;i<n;i++){
        unsigned char b=(unsigned char)raw[i];
        if(b=='+')b=' ';
        else if(b=='%'){
            if(n-i<3U)return false;
            int hi=hex((unsigned char)raw[i+1]),lo=hex((unsigned char)raw[i+2]);
            if(hi<0||lo<0)return false;
            b=(unsigned char)(hi*16+lo);i+=2;
        }
        if(b==0U||b>127U)return false;
        out[j++]=(char)b;
    }
    out[j]=0;*written=j;return true;
}
/* Rust signed decimal Option<i64>, with the same overflow class and ordering
 * as the existing V1 typed query extractor. Leading zeroes are legal. */
static const char *integer(const char *s,size_t n,int64_t *out){
    if(!n)return "cannot parse integer from empty string";
    size_t i=0;bool neg=false;
    if(s[i]=='+'||s[i]=='-'){neg=s[i]=='-';i++;}
    if(i==n)return "invalid digit found in string";
    uint64_t v=0,maximum=neg?(uint64_t)INT64_MAX+1U:(uint64_t)INT64_MAX;
    for(;i<n;i++){
        if(s[i]<'0'||s[i]>'9')return "invalid digit found in string";
        unsigned d=(unsigned)(s[i]-'0');
        if(v>(maximum-d)/10U)return neg?"number too small to fit in target type":"number too large to fit in target type";
        v=v*10U+d;
    }
    *out=neg?(v==maximum?INT64_MIN:-(int64_t)v):(int64_t)v;
    return NULL;
}
typedef struct {bool detail;char id[37];int64_t limit;} task_request;
typedef enum {REQUEST_HELD,REQUEST_OK,REQUEST_BAD_QUERY} request_state;
static request_state extract(const vr_v2_task_info_owner *o,task_request *q,vr_error *e){
    static const char base[]="/api/v2/tasks";
    const size_t base_len=sizeof(base)-1U;
    if(memcmp(o->method,"GET",4U)||o->target_length<base_len||o->target_length>MAX_TARGET||
       o->target[o->target_length]||memchr(o->target,0,o->target_length))return REQUEST_HELD;
    for(size_t i=0;i<o->target_length;i++){
        unsigned char b=(unsigned char)o->target[i];
        if(b<33U||b>126U||b=='#')return REQUEST_HELD;
    }
    const char *start=o->target,*end=start+o->target_length;
    const char *query=memchr(start,'?',o->target_length);
    const size_t path_len=query?(size_t)(query-start):o->target_length;
    if(path_len<base_len||memcmp(start,base,base_len))return REQUEST_HELD;
    if(path_len==base_len){q->detail=false;q->limit=50;}
    else if(path_len==base_len+37U&&start[base_len]=='/'&&canonical_uuid(start+base_len+1U,q->id)){
        /* Detail has Path<Uuid>, no Query extractor; any query is ignored. */
        q->detail=true;return REQUEST_OK;
    }else return REQUEST_HELD;
    if(!query)return REQUEST_OK;
    bool seen=false;
    char decoded[MAX_TARGET+1U];size_t length=0;
    for(const char *pair=query+1;pair<end;){
        const char *next=memchr(pair,'&',(size_t)(end-pair));if(!next)next=end;
        const char *eq=memchr(pair,'=',(size_t)(next-pair));if(!eq)eq=next;
        if(!decode(pair,(size_t)(eq-pair),decoded,&length))return REQUEST_HELD;
        if(length==5U&&!memcmp(decoded,"limit",5U)){
            if(seen){
                vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Failed to deserialize query string: duplicate field `limit`");
                return REQUEST_BAD_QUERY;
            }
            seen=true;
            const char *value=eq==next?next:eq+1;
            if(!decode(value,(size_t)(next-value),decoded,&length))return REQUEST_HELD;
            const char *why=integer(decoded,length,&q->limit);
            if(why){
                vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"Failed to deserialize query string: limit: %s",why);
                return REQUEST_BAD_QUERY;
            }
        }
        pair=next==end?end:next+1;
    }
    q->limit=q->limit<1?1:q->limit>200?200:q->limit;
    return REQUEST_OK;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return ok;
}
static bool fence(vr_db_transaction *tx,vr_v2_task_info_owner *o,vr_db_pool *db,
    const atomic_bool *cancelled,vr_error *e){
    if(!authority(o)||o->db!=db||atomic_load(&o->tainted)||!alive(cancelled))return false;
    if(!command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_task_info.%s",o->marker);
    if(n<=0||(size_t)n>=sizeof(key))return false;
    vr_db_result *r=NULL;
    bool ok=vr_db_transaction_query(tx,
        "SELECT current_database()=$1::text AND current_user=$2::text AND session_user=$2::text"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$3::text"
        " AND inet_server_addr() IS NULL AND inet_client_addr() IS NULL AND NOT pg_is_in_recovery()"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key=$4 AND value_json=to_jsonb($5::text))"
        " AND (SELECT count(*) FROM pg_stat_activity WHERE backend_type='client backend')=1"
        " AND EXISTS(SELECT 1 FROM pg_stat_activity WHERE pid=pg_backend_pid() AND backend_type='client backend'"
        " AND datname=current_database() AND usename=current_user)",
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&
        shape(r,1,1)&&vr_db_result_rows(r)==1;
    const char *yes=ok?vr_db_result_value(r,0,0,NULL):NULL;
    ok=yes&&!strcmp(yes,"t");vr_db_result_free(r);return ok;
}
bool vr_v2_task_info_read(vr_v2_task_info_owner *o,vr_db_pool *db,const atomic_bool *cancelled,
    vr_v2_task_info_result *out,vr_error *e){
    if(!authority(o)){if(e)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native task info owner not qualified");return false;}
    if(!o||!db||db!=o->db||!e||!out||out->body||out->length||out->status||!alive(cancelled)||
       atomic_load(&o->tainted)||!private_name(o->database)||!private_name(o->role)||
       !digits(o->system_id,sizeof(o->system_id))||!hex64(o->marker)){
        if(e)vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid native task info owner");
        return false;
    }
    bool expected=false;
    if(!atomic_compare_exchange_strong(&o->consumed,&expected,true)){
        vr_error_set(e,VR_ERROR_CONFLICT,"native task info owner already consumed");return false;
    }
    task_request q={0};request_state parsed=extract(o,&q,e);
    if(parsed==REQUEST_BAD_QUERY){
        if(!authority(o)||!alive(cancelled)||o->db!=db)return false;
        out->status=400;return true;
    }
    if(parsed!=REQUEST_OK){vr_error_set(e,VR_ERROR_UNAVAILABLE,"native task info raw request unqualified");return false;}
    char limit[24];
    int n=snprintf(limit,sizeof(limit),"%" PRId64,q.limit);
    if(n<=0||(size_t)n>=sizeof(limit))return false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    char *body=NULL;size_t used=0;bool ok=false,missing=false;
    size_t max=q.detail?1U:(size_t)q.limit;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !command(tx,"SET TRANSACTION READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",e)||
       !fence(tx,o,db,cancelled,e)||!vr_db_transaction_query(tx,q.detail?detail_sql:list_sql,
        1,(const char *const[]){q.detail?q.id:limit},&r,e)||!shape(r,2,max))goto done;
    missing=q.detail&&vr_db_result_rows(r)==0;
    if(!missing){
        body=malloc(MAX_BODY+1U);
        if(!body){vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"native task info allocation failed");goto done;}
        if(!q.detail)body[used++]='[';
        for(size_t i=0;i<vr_db_result_rows(r);i++){
            const char *sev=vr_db_result_value(r,i,0,NULL);
            if(!sev)goto done;
            if(strcmp(sev,"0")){
                vr_error_set(e,!strcmp(sev,"2")?VR_ERROR_INTERNAL:VR_ERROR_UNAVAILABLE,
                    "native task info outside qualified typed bounds");goto done;
            }
            size_t len=0;const char *raw=vr_db_result_value(r,i,1,&len);
            if(!alive(cancelled)||!raw||len<2||len>MAX_ROW||raw[0]!='{'||raw[len-1]!='}'||
               memchr(raw,0,len)||used>MAX_BODY-2||len>MAX_BODY-used-2){
                vr_error_set(e,VR_ERROR_UNAVAILABLE,"native task info outside response bounds");goto done;
            }
            if(!q.detail&&i)body[used++]=',';
            memcpy(body+used,raw,len);used+=len;
        }
        if(!q.detail)body[used++]=']';
        body[used]=0;
    }
    if(!fence(tx,o,db,cancelled,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok){atomic_store(&o->tainted,true);goto done;}
    if(!authority(o)||!alive(cancelled)||o->db!=db){ok=false;goto done;}
    if(missing){out->status=404;vr_error_set(e,VR_ERROR_NOT_FOUND,"task %s",q.id);}
    else{out->status=200;out->body=body;out->length=used;body=NULL;vr_error_clear(e);}
done:
    vr_db_result_free(r);free(body);
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native task info held");
    return ok;
}
