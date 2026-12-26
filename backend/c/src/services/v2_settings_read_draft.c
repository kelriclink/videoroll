#include "videoroll/v2_settings_read_draft.h"
#include "videoroll/json.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#define VALUE_CAP (256U*1024U)
#define RESPONSE_CAP (4U*1024U*1024U)
#define SECTION_CAP 128U
typedef struct {const char *section,*key;} section;
static const section sections[]={
    {"auto","subtitle.auto_profile"},{"asr","subtitle.asr"},{"translate","subtitle.translate"},
    {"youtube","youtube.settings"},{"render","subtitle.render"},{"publish","publish.settings"},
    {"dubbing","dubbing.settings"},{"review","publish.review.settings"},{"storage","storage.settings"},
    {"agent","translate.agent"},{"rag","subtitle.rag"}
};
#define SECTION_COUNT (sizeof(sections)/sizeof(sections[0]))
struct vr_v2_settings_read_owner {
    vr_db_pool *db;const atomic_bool *cancel;
    bool list;char section[SECTION_CAP+1];size_t section_length;
    /* Future exact protected Path<String> and private fixture identity. */
    char database[64],role[64],system_id[21],marker[65];
    atomic_bool consumed,tainted;
};
/* Hard off, no constructor, no compile-time or caller-controlled authority. */
static bool authority(const vr_v2_settings_read_owner *o){(void)o;return false;}
static bool current(const vr_v2_settings_read_owner *o,vr_db_pool *db,const atomic_bool *cancel){
    return authority(o)&&o&&db&&o->db==db&&cancel&&o->cancel==cancel&&!atomic_load(cancel)&&!atomic_load(&o->tainted);
}
static bool name(const char s[64]){
    const char *end=memchr(s,0,64);if(!end||end-s<=8||memcmp(s,"vr_b236_",8))return false;
    for(const char *p=s;p<end;p++)if(!strchr("abcdefghijklmnopqrstuvwxyz0123456789_",*p))return false;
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
static bool shape(vr_db_result *r,size_t rows,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==rows&&vr_db_result_columns(r)==cols;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);vr_db_result_free(r);return ok;
}
static bool fence(vr_db_transaction *tx,const vr_v2_settings_read_owner *o,vr_db_pool *db,const atomic_bool *cancel,vr_error *e){
    if(!current(o,db,cancel)||!command(tx,"SELECT pg_stat_clear_snapshot()",e))return false;
    char key[96];int n=snprintf(key,sizeof(key),"fixture.v2_settings_read.%s",o->marker);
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
        5,(const char *const[]){o->database,o->role,o->system_id,key,o->marker},&r,e)&&shape(r,1,1);
    const char *yes=ok?vr_db_result_value(r,0,0,NULL):NULL;
    ok=yes&&!strcmp(yes,"t");vr_db_result_free(r);return ok;
}
/* Rust mask_secrets matches ASCII case-folded substrings of OBJECT keys
 * only. strpos, not LIKE (which would treat underscores as wildcards).
 * Traverse arrays with zero-based indices and stop beneath masked parents.
 * The original Value is qualified in DB before recursion; no unredacted
 * settings data is selected into libpq, even when proof fails. */
#define LOWER_KEY "translate(child.key,'ABCDEFGHIJKLMNOPQRSTUVWXYZ','abcdefghijklmnopqrstuvwxyz')"
#define SECRET_KEY "(strpos(" LOWER_KEY ",'password')>0 OR strpos(" LOWER_KEY ",'api_key')>0" \
    " OR strpos(" LOWER_KEY ",'secret')>0 OR strpos(" LOWER_KEY ",'token')>0" \
    " OR strpos(" LOWER_KEY ",'cookie')>0 OR strpos(" LOWER_KEY ",'authorization')>0" \
    " OR strpos(" LOWER_KEY ",'credential')>0 OR strpos(" LOWER_KEY ",'private_key')>0)"
/* A generic Value may contain historical decimal/depth values outside
 * verified serde_json behavior. Hold before returning any view, including
 * if such a value resides inside a masked field (Rust parses it first). */
#define VALUE_INVALID "jsonb_path_exists(value_json,'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))')"
#define VALUE_HELD "(jsonb_path_exists(value_json,'strict $.**{127} ? (@.type() == \"object\" || @.type() == \"array\")')" \
    " OR EXISTS(SELECT 1 FROM jsonb_path_query(value_json,'strict $.** ? (@.type() == \"number\")') n(v)" \
    " WHERE NOT CASE WHEN n.v::text ~ '^(0|-?[1-9][0-9]*)$' THEN n.v::numeric BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric" \
    " ELSE n.v::text ~ '^-?[0-9]+[.][0-9]+$' AND length(translate(n.v::text,'-.',''))<=15 END))"
static const char read_sql[]=
    "WITH RECURSIVE selected AS MATERIALIZED (SELECT version,value_json FROM app_settings WHERE key=$1),"
    " base AS MATERIALIZED (SELECT version,CASE WHEN version IS NOT NULL AND value_json IS NOT NULL"
    " AND octet_length(value_json::text)<=262144 THEN CASE WHEN NOT " VALUE_INVALID " AND NOT " VALUE_HELD
    " THEN value_json END END AS safe FROM selected),"
    " walk(path,value,masked,level) AS ("
    " SELECT ARRAY[]::text[],safe,false,0 FROM base WHERE safe IS NOT NULL"
    " UNION ALL SELECT w.path||ARRAY[child.key],child.value,child.object_key AND " SECRET_KEY ",w.level+1"
    " FROM walk w CROSS JOIN LATERAL ("
    " SELECT key,value,true AS object_key FROM jsonb_each(CASE WHEN NOT w.masked AND w.level<127"
    " AND jsonb_typeof(w.value)='object' THEN w.value ELSE '{}'::jsonb END)"
    " UNION ALL SELECT (ordinality-1)::text,value,false FROM jsonb_array_elements(CASE WHEN NOT w.masked AND w.level<127"
    " AND jsonb_typeof(w.value)='array' THEN w.value ELSE '[]'::jsonb END) WITH ORDINALITY"
    " ) child),"
    " bounds AS MATERIALIZED (SELECT count(*) n,count(*) FILTER(WHERE masked) masks,"
    " COALESCE(bool_or(level>=127 AND NOT masked AND jsonb_typeof(value) IN ('object','array')),false) deep FROM walk),"
    " targets AS MATERIALIZED (SELECT row_number() OVER(ORDER BY path) n,path,"
    " jsonb_build_object('configured',value<>'null'::jsonb AND value<>'\"\"'::jsonb) replacement"
    " FROM walk WHERE masked),"
    /* Sequential disjoint jsonb_set rewrites are bounded; verify every
     * original mask path after the final rewrite. Empty root is legitimate
     * JSON null/scalar/array, unlike missing app_settings row. */
    " redacted(step,value) AS (SELECT 0::bigint,safe FROM base CROSS JOIN bounds"
    " WHERE safe IS NOT NULL AND n<=8192 AND masks<=256 AND NOT deep"
    " UNION ALL SELECT r.step+1,jsonb_set(r.value,t.path,t.replacement,false)"
    " FROM redacted r JOIN targets t ON t.n=r.step+1),"
    " final AS MATERIALIZED (SELECT value FROM redacted CROSS JOIN bounds WHERE step=masks"
    " AND NOT EXISTS(SELECT 1 FROM targets t WHERE (redacted.value #> t.path) IS DISTINCT FROM t.replacement))"
    " SELECT version::text,(SELECT value::text FROM final WHERE octet_length(value::text)<=262144) FROM base";
static bool secure_key(const char *key,size_t n){
    static const char *const needles[]={"password","api_key","secret","token","cookie","authorization","credential","private_key"};
    for(size_t k=0;k<sizeof(needles)/sizeof(*needles);++k){
        size_t m=strlen(needles[k]);if(m>n)continue;
        for(size_t i=0;i<=n-m;i++){
            size_t j=0;for(;j<m;j++){char ch=key[i+j];if(ch>='A'&&ch<='Z')ch=(char)(ch-'A'+'a');if(ch!=needles[k][j])break;}
            if(j==m)return true;
        }
    }
    return false;
}
/* Defense-in-depth on already masked output, not a raw secret reader.
 * Any unexpected secure field shape or excess nodes holds the whole view. */
static bool masked(const vr_json_document *d,vr_json_value v,unsigned level,size_t *nodes){
    if(!v||level>127||++*nodes>8192)return false;
    if(vr_json_value_is_object(d,v)){
        size_t n=vr_json_value_size(d,v);if(n>1024)return false;
        for(size_t i=0;i<n;i++){
            const char *key=NULL;size_t len=0;vr_json_value child=NULL;
            if(!vr_json_object_entry_at(d,v,i,&key,&len,&child)||!key) return false;
            if(secure_key(key,len)){
                bool configured=false;
                if(!vr_json_value_is_object(d,child)||vr_json_value_size(d,child)!=1||
                   !vr_json_value_is_bool(d,vr_json_object_get_value(d,child,"configured"),&configured))return false;
            }else if(!masked(d,child,level+1,nodes))return false;
        }
    }else if(vr_json_value_is_array(d,v)){
        size_t n=vr_json_value_size(d,v);if(n>8192)return false;
        for(size_t i=0;i<n;i++)if(!masked(d,vr_json_array_get_value(d,v,i),level+1,nodes))return false;
    }
    return true;
}
static bool version(const char *s,int32_t *out){
    if(!s||!*s)return false;
    char *end=NULL;errno=0;long long n=strtoll(s,&end,10);
    if(errno||!end||*end||n<INT32_MIN||n>INT32_MAX)return false;
    char check[24];int len=snprintf(check,sizeof(check),"%" PRId32,(int32_t)n);
    if(len<=0||(size_t)len>=sizeof(check)||strcmp(check,s))return false;
    *out=(int32_t)n;return true;
}
typedef struct {char *p;size_t n;} buffer;
static bool append(buffer *b,const char *p,size_t n){
    if(!p||n>RESPONSE_CAP-b->n)return false;
    char *next=realloc(b->p,b->n+n+1);if(!next)return false;
    b->p=next;memcpy(b->p+b->n,p,n);b->n+=n;b->p[b->n]=0;return true;
}
static bool encode_view(buffer *b,const section *s,int32_t v,const char *source,const char *value,size_t n){
    char prefix[192];int written=snprintf(prefix,sizeof(prefix),"{\"section\":\"%s\",\"key\":\"%s\",\"version\":%" PRId32 ",\"source\":\"%s\",\"value\":",
        s->section,s->key,v,source);
    return written>0&&(size_t)written<sizeof(prefix)&&append(b,prefix,(size_t)written)&&append(b,value,n)&&append(b,"}",1);
}
static bool current_view(vr_db_transaction *tx,const section *s,buffer *b,vr_error *e){
    vr_db_result *r=NULL;vr_json_document *doc=NULL;char *encoded=NULL;size_t raw_n=0,n=0,nodes=0;
    int32_t v=0;bool ok=false;
    if(!vr_db_transaction_query(tx,read_sql,1,(const char *const[]){s->key},&r,e))goto done;
    if(shape(r,0,2)){ok=encode_view(b,s,0,"default","{}",2);goto done;}
    if(!shape(r,1,2)||!version(vr_db_result_value(r,0,0,NULL),&v))goto done;
    const char *raw=vr_db_result_value(r,0,1,&raw_n);
    if(!raw||!raw_n||raw_n>VALUE_CAP||memchr(raw,0,raw_n)||!vr_json_parse(raw,raw_n,VALUE_CAP,&doc,e)||
       !masked(doc,vr_json_root_value(doc),0,&nodes)||!vr_json_write_canonical(doc,VALUE_CAP,&encoded,&n,e))goto done;
    /* Rust SettingsView order retained, nested serde Value keys canonical.
     * Numeric spelling/raw extractor/PG recursive projection remain
     * unqualified pending centralized differential evidence. */
    ok=encode_view(b,s,v,"app_settings",encoded,n);
done:
    free(encoded);vr_json_document_free(doc);vr_db_result_free(r);return ok;
}
bool vr_v2_settings_read(vr_v2_settings_read_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_v2_settings_read_result *out,vr_error *e){
    if(!current(o,db,cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native V2 settings owner not qualified");return false;
    }
    if(!out||out->state!=VR_V2_SETTINGS_HELD||out->status||out->body||out->length||!e||
       !name(o->database)||!name(o->role)||!digits(o->system_id,sizeof(o->system_id))||!hex64(o->marker)||
       (o->list?o->section_length!=0:o->section_length>SECTION_CAP||o->section[o->section_length]!=0||memchr(o->section,0,o->section_length)))return false;
    bool unused=false;if(!atomic_compare_exchange_strong(&o->consumed,&unused,true))return false;
    size_t selected=SECTION_COUNT;
    if(!o->list){
        for(size_t i=0;i<SECTION_COUNT;i++)if(o->section_length==strlen(sections[i].section)&&
           !memcmp(o->section,sections[i].section,o->section_length)){selected=i;break;}
        if(selected==SECTION_COUNT){
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"settings section is not supported by v2");
            out->state=VR_V2_SETTINGS_INVALID;out->status=400;return true;
        }
    }
    vr_db_transaction *tx=NULL;buffer body={0};bool ok=false;
    if(!vr_db_transaction_begin(db,&tx,e)||!command(tx,"SET TRANSACTION READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||!command(tx,"SET LOCAL lock_timeout='250ms'",e))goto done;
    if(o->list){
        if(!append(&body,"[",1))goto done;
        for(size_t i=0;i<SECTION_COUNT;i++){
            if((i&&!append(&body,",",1))||!fence(tx,o,db,cancel,e)||!current_view(tx,&sections[i],&body,e))goto done;
        }
        if(!append(&body,"]",1))goto done;
    }else if(!fence(tx,o,db,cancel,e)||!current_view(tx,&sections[selected],&body,e))goto done;
    if(!fence(tx,o,db,cancel,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok){atomic_store(&o->tainted,true);goto done;}
    if(!current(o,db,cancel)){ok=false;goto done;}
    out->state=VR_V2_SETTINGS_READ;out->status=200;out->body=body.p;out->length=body.n;body.p=NULL;
done:
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
    free(body.p);
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native V2 settings view held");
    return ok;
}
