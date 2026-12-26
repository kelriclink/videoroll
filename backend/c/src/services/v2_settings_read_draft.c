#include "videoroll/v2_settings_read_draft.h"
#include "videoroll/json.h"
#include "videoroll/model_provider.h"
#include <yyjson.h>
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
    bool list,patch;char section[SECTION_CAP+1];size_t section_length;
    /* Future exact protected Path<String> and private fixture identity. */
    char database[64],role[64],system_id[21],marker[65];
    /* Future typed PatchSettings owner: exact normalized serde Value JSON,
     * not raw user framing; expected_version extracted as i32. */
    int32_t expected_version,acknowledged_version;
    const char *patch_value;size_t patch_length;
    char expected_digest[65];
    atomic_bool consumed,tainted,acknowledged;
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
    if(!out||out->state!=VR_V2_SETTINGS_HELD||out->status||out->body||out->length||!e||o->patch||
       out->mutation_attempted||out->commit_acknowledged||atomic_load(&o->acknowledged)||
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

/* Generic versioned PUT. Exact typed request normalization is owned
 * upstream; original Rust raw Axum/serde extraction remains unminted. */
#define PATCH_CAP (256U*1024U)
#define FIELD_CAP 100000U
static bool compact_frame(const char *p,size_t n){
    unsigned depth=0;bool quoted=false,escaped=false;
    for(size_t i=0;i<n;i++){
        unsigned char ch=(unsigned char)p[i];
        if(quoted){if(escaped)escaped=false;else if(ch=='\\')escaped=true;else if(ch=='"')quoted=false;continue;}
        if(ch=='"')quoted=true;else if(ch=='{'||ch=='['){if(++depth>127)return false;}
        else if(ch=='}'||ch==']'){if(!depth)return false;--depth;}
        else if(ch<=0x20)return false; /* serde_json::to_vec is compact. */
    }
    return !depth&&!quoted&&!escaped;
}
static bool lexical_less(const char *a,size_t an,const char *b,size_t bn){
    size_t n=an<bn?an:bn;int cmp=memcmp(a,b,n);return cmp<0||(cmp==0&&an<bn);
}
static bool exact_key_error(vr_error *e,const char *key,size_t n){
    /* Rust Debug double quotes, exact ordinary printable label subset.
     * Exotic escaping / truncation stays held, not fabricated errors. */
    if(n>180)return false;
    for(size_t i=0;i<n;i++)if((unsigned char)key[i]<0x20||(unsigned char)key[i]>0x7e||key[i]=='"'||key[i]=='\\')return false;
    vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"settings key \"%.*s\" cannot be edited here",(int)n,key);return true;
}
/* At a normalized object's next key, skip its JSON string and count the
 * complete compact value bytes (not an alternate C serializer). The parsed
 * object's independently checked key order is serde's sorted Value order. */
static bool field_span(const char *p,size_t n,size_t *cursor,size_t *length){
    size_t i=*cursor;if(i>=n||p[i++]!='"')return false;
    bool escaped=false,closed=false;
    while(i<n){char c=p[i++];if(escaped)escaped=false;else if(c=='\\')escaped=true;else if(c=='"'){closed=true;break;}}
    if(!closed||i>=n||p[i++]!=':')return false;
    size_t begin=i;unsigned depth=0;bool quoted=false;
    for(;i<n;i++){
        char c=p[i];if(quoted){if(escaped)escaped=false;else if(c=='\\')escaped=true;else if(c=='"')quoted=false;continue;}
        if(c=='"')quoted=true;else if(c=='{'||c=='[')++depth;
        else if(c=='}'||c==']'){if(!depth)break;--depth;}
        else if(c==','&&!depth)break;
    }
    if(i>=n||i==begin||quoted||depth||(p[i]!=','&&p[i]!='}'))return false;
    *length=i-begin;*cursor=i;return true;
}
static bool nested_safe(const vr_json_document *d,vr_json_value v,unsigned level,size_t *nodes){
    if(!v||level>127||++*nodes>8192)return false;
    if(vr_json_value_is_object(d,v)){
        size_t n=vr_json_value_size(d,v);const char *previous=NULL;size_t prev_n=0;
        if(n>1024)return false;
        for(size_t i=0;i<n;i++){
            const char *key=NULL;size_t len=0;vr_json_value child=NULL;
            if(!vr_json_object_entry_at(d,v,i,&key,&len,&child)||!key||memchr(key,0,len)||
               (previous&&!lexical_less(previous,prev_n,key,len))||secure_key(key,len)||!nested_safe(d,child,level+1,nodes))return false;
            previous=key;prev_n=len;
        }
    }else if(vr_json_value_is_array(d,v)){
        size_t n=vr_json_value_size(d,v);if(n>8192)return false;
        for(size_t i=0;i<n;i++)if(!nested_safe(d,vr_json_array_get_value(d,v,i),level+1,nodes))return false;
    }else{
        const char *text=NULL;size_t len=0;
        if(vr_json_value_is_string(d,v,&text,&len)&&memchr(text,0,len))return false;
    }
    return true;
}
static bool retired(const char *key,size_t n){
    return (n==6&&!memcmp(key,"openai",6))||(n>=7&&!memcmp(key,"openai_",7))||(n>=9&&!memcmp(key,"cerebras_",9));
}
static bool auto_model(const char *key,size_t n){
    return (n==strlen("translate_model_provider_id")&&!memcmp(key,"translate_model_provider_id",n))||
           (n==strlen("translate_model_id")&&!memcmp(key,"translate_model_id",n));
}
/* Return 200 for admitted semantic input, 400 only exact Rust validation
 * errors, 0 for nonqualified typed/secret/auto-provider branches. */
static unsigned validate_patch(const vr_v2_settings_read_owner *o,const section *s,bool *needs_model,vr_error *e){
    vr_json_document *d=NULL;unsigned status=0;
    if(!o->patch_value||!o->patch_length||o->patch_length>PATCH_CAP||
       !compact_frame(o->patch_value,o->patch_length)||
       !vr_json_parse(o->patch_value,o->patch_length,PATCH_CAP,&d,e))goto done;
    if(!vr_json_root_is_object(d)){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"settings payload must be a JSON object");status=400;goto done;}
    vr_json_value root=vr_json_root_value(d);size_t count=vr_json_value_size(d,root);
    if(count>256){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"too many settings fields");status=400;goto done;}
    size_t cursor=1;const char *previous=NULL;size_t prev_n=0;bool retired_field=false,model_field=false;
    for(size_t i=0;i<count;i++){
        const char *key=NULL;size_t key_n=0,value_n=0;vr_json_value v=NULL;
        if(!vr_json_object_entry_at(d,root,i,&key,&key_n,&v)||!key||
           (previous&&!lexical_less(previous,prev_n,key,key_n))||
           !field_span(o->patch_value,o->patch_length,&cursor,&value_n)||
           (i+1<count?o->patch_value[cursor]!=',':o->patch_value[cursor]!='}'))goto done;
        ++cursor;previous=key;prev_n=key_n;
        if(!key_n||key_n>128||secure_key(key,key_n)){
            if(exact_key_error(e,key,key_n))status=400;
            goto done;
        }
        if(value_n>FIELD_CAP){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"settings value exceeds budget");status=400;goto done;}
        if(retired(key,key_n))retired_field=true;
        if(auto_model(key,key_n))model_field=true;
    }
    if(count?cursor!=o->patch_length:(o->patch_length!=2||memcmp(o->patch_value,"{}",2)))goto done;
    if(!strcmp(s->section,"translate")&&retired_field){
        vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"retired model connection settings; use model services");status=400;goto done;
    }
    size_t nodes=0;if(!nested_safe(d,root,0,&nodes))goto done;
    /* Validate merged auto selection only after version comparison, under
     * the original advisory lock. No credential-bearing branch is admitted. */
    *needs_model=!strcmp(s->section,"auto")&&model_field;
    status=200;
done:
    vr_json_document_free(d);return status;
}
/* All original unmasked values stay in PostgreSQL. Normalize non-object
 * old Value to {} as Rust does, shallow concatenate patch, strip retired
 * translate keys from the merged object. The same expression supplies
 * expected digest and atomic writes; compare only private SHA and version. */
#define CLEAN_MERGE "(CASE WHEN $1::text='subtitle.translate' THEN merged-ARRAY(" \
    "SELECT k FROM jsonb_object_keys(merged) AS a(k) WHERE k='openai' OR left(k,7)='openai_' OR left(k,9)='cerebras_') ELSE merged END)"
#define DIGEST(v) "encode(sha256(convert_to(" v "::text,'UTF8')),'hex')"
static const char patch_lock_sql[]=
    "WITH old AS MATERIALIZED (SELECT version,value_json FROM app_settings WHERE key=$1 FOR UPDATE),"
    " qualified AS MATERIALIZED (SELECT version,CASE WHEN version IS NOT NULL AND value_json IS NOT NULL"
    " AND octet_length(value_json::text)<=262144 THEN CASE WHEN NOT " VALUE_INVALID " AND NOT " VALUE_HELD
    " THEN CASE WHEN jsonb_typeof(value_json)='object' THEN value_json ELSE '{}'::jsonb END END END AS obj FROM old),"
    " candidate AS MATERIALIZED (SELECT true AS existed,version,obj||$2::jsonb merged FROM qualified"
    " UNION ALL SELECT false,0,$2::jsonb WHERE NOT EXISTS(SELECT 1 FROM old)),"
    " cleaned AS MATERIALIZED (SELECT existed,version," CLEAN_MERGE " AS value_json FROM candidate)"
    " SELECT existed::text,version::text,CASE WHEN octet_length(value_json::text)<=262144"
    " AND NOT " VALUE_INVALID " AND NOT " VALUE_HELD " THEN " DIGEST("value_json") " END FROM cleaned";
static const char patch_update_sql[]=
    "WITH candidate AS MATERIALIZED (SELECT (CASE WHEN jsonb_typeof(value_json)='object' THEN value_json ELSE '{}'::jsonb END)||$2::jsonb merged"
    " FROM app_settings WHERE key=$1 AND version=$3::integer),"
    " cleaned AS MATERIALIZED (SELECT " CLEAN_MERGE " AS value_json FROM candidate)"
    " UPDATE app_settings a SET value_json=c.value_json,version=a.version+1,updated_at=now() FROM cleaned c"
    " WHERE a.key=$1 AND a.version=$3::integer AND " DIGEST("c.value_json") "=$4"
    " RETURNING a.version::text," DIGEST("a.value_json");
static const char patch_insert_sql[]=
    "WITH candidate AS MATERIALIZED (SELECT $2::jsonb merged),"
    " cleaned AS MATERIALIZED (SELECT " CLEAN_MERGE " AS value_json FROM candidate)"
    " INSERT INTO app_settings(key,value_json,version) SELECT $1,c.value_json,1 FROM cleaned c"
    " WHERE " DIGEST("c.value_json") "=$3 ON CONFLICT(key) DO NOTHING"
    " RETURNING version::text," DIGEST("value_json");
static bool copy_digest(vr_db_result *r,size_t col,char out[65]){
    size_t n=0;const char *p=vr_db_result_value(r,0,col,&n);
    if(!p||n!=64)return false;
    memcpy(out,p,n);out[n]=0;return hex64(out);
}
static bool proof(vr_db_result *r,int32_t expected,const char *digest){
    int32_t v=0;char d[65];
    return shape(r,1,2)&&version(vr_db_result_value(r,0,0,NULL),&v)&&v==expected&&copy_digest(r,1,d)&&!strcmp(d,digest);
}
/* B247: only the selected noncredential fields of the merged auto
 * profile cross PostgreSQL. The old profile has already passed B241's
 * locked typed Value/digest qualification. No raw row or catalog read. */
static const char selection_profile_sql[]=
    "WITH candidate AS MATERIALIZED (SELECT COALESCE((SELECT CASE WHEN jsonb_typeof(value_json)='object'"
    " THEN value_json ELSE '{}'::jsonb END FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb)||$1::jsonb AS p)"
    " SELECT CASE WHEN COALESCE(octet_length(p->>'translate_model_provider_id'),0)<=4096"
    " AND COALESCE(octet_length(p->>'translate_model_id'),0)<=4096 THEN jsonb_build_object("
    " 'translate_model_provider_id',CASE WHEN jsonb_typeof(p->'translate_model_provider_id')='string' THEN p->'translate_model_provider_id' END,"
    " 'translate_model_id',CASE WHEN jsonb_typeof(p->'translate_model_id')='string' THEN p->'translate_model_id' END)::text END FROM candidate";
/* Exact ordinary origin subset before any URL bytes cross the DB layer:
 * lowercase ASCII FQDN HTTPS or exact Rust localhost/127.0.0.1 HTTP,
 * optional canonical port (validated range again in C), and only public
 * standard chat endpoint paths. No userinfo/query/fragment/encoded path.
 * A nonmatching URL is held, NOT a semantic Rust URL rejection. */
#define SAFE_BASE "((base COLLATE \"C\" ~ '^https://([a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?[.])+[a-z]{2,63}(:[1-9][0-9]{0,4})?(/|/v1/?|/chat/completions|/v1/chat/completions)?$' AND strpos(base,'xn--')=0)" \
    " OR base COLLATE \"C\" ~ '^http://(127[.]0[.]0[.]1|localhost)(:[1-9][0-9]{0,4})?(/|/v1/?|/chat/completions|/v1/chat/completions)?$')"
#define TOKEN_VALUE(field,digits) "(CASE jsonb_typeof(" field ") WHEN 'number' THEN CASE WHEN octet_length(" field "::text)<=16 THEN " field " END" \
    " WHEN 'string' THEN CASE WHEN (" field "#>>'{}') COLLATE \"C\" ~ '^[+]?[0-9]+$' AND length(" digits ") BETWEEN 1 AND 16 THEN to_jsonb(" digits ") END END)"
static const char selection_catalog_sql[]=
    "WITH original AS MATERIALIZED (SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),"
    " raw AS MATERIALIZED (SELECT value_json FROM original UNION ALL SELECT '{}'::jsonb WHERE NOT EXISTS(SELECT 1 FROM original)),"
    " qualified AS MATERIALIZED (SELECT CASE WHEN value_json IS NOT NULL AND octet_length(value_json::text)<=262144"
    " THEN CASE WHEN NOT " VALUE_INVALID " AND NOT " VALUE_HELD " THEN value_json END END AS q FROM raw),"
    " rows AS MATERIALIZED (SELECT q IS NOT NULL AS ok,CASE WHEN jsonb_typeof(q->'providers')='array' THEN q->'providers' ELSE '[]'::jsonb END AS items FROM qualified),"
    " p AS MATERIALIZED (SELECT a.item FROM rows CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN ok AND jsonb_array_length(items)<=200"
    " THEN items ELSE '[]'::jsonb END) WITH ORDINALITY a(item,ord) WHERE jsonb_typeof(a.item->'id')='string'"
    " AND (a.item->>'id') COLLATE \"C\"=$1::text COLLATE \"C\" ORDER BY a.ord LIMIT 1),"
    " m AS MATERIALIZED (SELECT a.item FROM p CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(p.item->'models')='array'"
    " THEN p.item->'models' ELSE '[]'::jsonb END) WITH ORDINALITY a(item,ord) WHERE jsonb_typeof(a.item->'id')='string'"
    " AND (a.item->>'id') COLLATE \"C\"=$2::text COLLATE \"C\" ORDER BY a.ord LIMIT 1),"
    " metadata AS MATERIALIZED (SELECT CASE WHEN jsonb_typeof(item->'base_url')='string' THEN item->>'base_url' END AS base,"
    " CASE WHEN jsonb_typeof(item->'api_type')='string' THEN item->>'api_type' ELSE 'openai' END AS api,"
    /* Exact no-secret Rust decode inputs only. Unknown/nonempty strings
     * NEVER leave PostgreSQL, and are not replaced by a fake empty key. */
    " CASE WHEN jsonb_typeof(item->'api_key_enc')='string' THEN (item->>'api_key_enc') COLLATE \"C\" IN ('','dbplain:v1:')"
    " ELSE true END AS credentialless FROM p),"
    " token_fields AS MATERIALIZED (SELECT item->'context_window' ctx,item->'max_output_tokens' output FROM m),"
    " token_text AS MATERIALIZED (SELECT ctx,output,ltrim(ltrim(ctx#>>'{}','+'),'0') ctx_digits,"
    " ltrim(ltrim(output#>>'{}','+'),'0') output_digits FROM token_fields),"
    " tokens AS MATERIALIZED (SELECT " TOKEN_VALUE("ctx","ctx_digits") " ctx,"
    TOKEN_VALUE("output","output_digits") " output FROM token_text),"
    " safe AS MATERIALIZED (SELECT base,api,credentialless FROM metadata WHERE credentialless"
    " AND api COLLATE \"C\" IN ('openai','cerebras') AND octet_length(base)<=2048 AND " SAFE_BASE ")"
    " SELECT jsonb_build_object('qualified',rows.ok,'count',jsonb_array_length(items),"
    " 'provider_found',EXISTS(SELECT 1 FROM p),'model_found',EXISTS(SELECT 1 FROM m),"
    " 'base_present',COALESCE((SELECT base IS NOT NULL FROM metadata),false),"
    " 'api_ok',COALESCE((SELECT api COLLATE \"C\" IN ('openai','cerebras') FROM metadata),false),"
    " 'credentialless',COALESCE((SELECT credentialless FROM metadata),false),"
    " 'context_window',(SELECT ctx FROM tokens),'max_output_tokens',(SELECT output FROM tokens),"
    " 'catalog',(SELECT jsonb_build_object('providers',jsonb_build_array(jsonb_build_object("
    " 'id',$1::text,'base_url',base,'api_type',api,'models',jsonb_build_array(jsonb_build_object('id',$2::text,"
    " 'context_window',tokens.ctx,'max_output_tokens',tokens.output))))) FROM safe CROSS JOIN tokens))::text FROM rows";
static bool flag(yyjson_val *root,const char *key,bool *value){
    yyjson_val *v=yyjson_obj_get(root,key);if(!yyjson_is_bool(v))return false;*value=yyjson_get_bool(v);return true;
}
static bool alpha(char ch){return ch>='a'&&ch<='z';}
static bool digit(char ch){return ch>='0'&&ch<='9';}
static bool host_label(const char *p,size_t n){
    if(!n||n>63||p[0]=='-'||p[n-1]=='-'||(n>=4&&!memcmp(p,"xn--",4)))return false;
    for(size_t i=0;i<n;i++)if(!alpha(p[i])&&!digit(p[i])&&p[i]!='-')return false;
    return true;
}
static bool strict_base(const char *base,size_t n){
    if(!base||!n||n>2048||memchr(base,0,n))return false;
    bool https=n>=8&&!memcmp(base,"https://",8),http=n>=7&&!memcmp(base,"http://",7);
    if(!https&&!http)return false;
    size_t begin=https?8:7,end=begin,last=begin;
    while(end<n&&base[end]!=':'&&base[end]!='/')++end;
    if(http){if(!((end-begin==9&&!memcmp(base+begin,"127.0.0.1",9))||
        (end-begin==9&&!memcmp(base+begin,"localhost",9))))return false;}
    else{
        if(end-begin>253)return false;
        for(size_t i=begin;i<end;i++)if(base[i]=='.'){
            if(!host_label(base+last,i-last))return false;
            last=i+1;
        }
        if(last==begin||end-last<2||!host_label(base+last,end-last))return false;
        for(size_t i=last;i<end;i++)if(!alpha(base[i]))return false;
    }
    if(end<n&&base[end]==':'){
        size_t start=++end;unsigned port=0;
        while(end<n&&digit(base[end])){if(end-start>=5)return false;port=port*10U+(unsigned)(base[end++]-'0');}
        if(end==start||!port||port>65535U||base[start]=='0')return false;
    }
    static const char *const allowed[]={"","/","/v1","/v1/","/chat/completions","/v1/chat/completions"};
    for(size_t i=0;i<sizeof(allowed)/sizeof(*allowed);i++)if(n-end==strlen(allowed[i])&&!memcmp(base+end,allowed[i],n-end))return true;
    return false;
}
static unsigned selection_error(vr_error *e,unsigned status,const char *detail){
    vr_error_set(e,status==404?VR_ERROR_NOT_FOUND:VR_ERROR_INVALID_ARGUMENT,"%s",detail);return status;
}
/* Called after original expected_version comparison and before any UPDATE.
 * Existing model_provider core is reused, but only on an exact no-credential
 * snapshot. It cannot read Fernet keys through this branch; an unknown key
 * causes a hold. No transport, provider test or network call. */
static unsigned check_selection(vr_db_transaction *tx,vr_v2_settings_read_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_error *e){
    vr_db_result *r=NULL;yyjson_doc *profile=NULL,*meta=NULL;char *provider=NULL,*model=NULL;
    vr_model_provider resolved={0};unsigned status=0;
    size_t n=0;const char *raw=NULL;
    if(!fence(tx,o,db,cancel,e)||!vr_db_transaction_query(tx,selection_profile_sql,1,
       (const char *const[]){o->patch_value},&r,e)||!shape(r,1,1))goto done;
    raw=vr_db_result_value(r,0,0,&n);if(!raw||!n||n>32768)goto done;
    profile=yyjson_read(raw,n,0);if(!profile)goto done;
    if(!vr_model_provider_select(yyjson_doc_get_root(profile),"","",&provider,&model,e)){
        if(e->code==VR_ERROR_INVALID_ARGUMENT&&!strcmp(e->message,"select a model in the global model service settings"))status=400;
        goto done;
    }
    if(!strcmp(provider,"index_translate")){
        status=!strcmp(model,"Index-Translate-35B-A3B")?200:selection_error(e,400,"invalid Index-Translate model");goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!fence(tx,o,db,cancel,e)||!vr_db_transaction_query(tx,selection_catalog_sql,2,
       (const char *const[]){provider,model},&r,e)||!shape(r,1,1))goto done;
    raw=vr_db_result_value(r,0,0,&n);if(!raw||!n||n>32768)goto done;
    meta=yyjson_read(raw,n,0);if(!meta)goto done;
    yyjson_val *root=yyjson_doc_get_root(meta),*count=yyjson_obj_get(root,"count");
    bool qualified=false,p=false,m=false,base_present=false,api_ok=false,credentialless=false;
    if(!flag(root,"qualified",&qualified)||!qualified||!yyjson_is_uint(count)||
       !flag(root,"provider_found",&p)||!flag(root,"model_found",&m)||!flag(root,"base_present",&base_present)||
       !flag(root,"api_ok",&api_ok)||!flag(root,"credentialless",&credentialless))goto done;
    if(yyjson_get_uint(count)>200){status=selection_error(e,400,"provider catalog exceeds configured limit");goto done;}
    if(!p){status=selection_error(e,404,"selected translation provider was removed");goto done;}
    if(!m){status=selection_error(e,404,"selected translation model was removed");goto done;}
    if(!base_present){status=selection_error(e,400,"translation provider base_url absent");goto done;}
    if(!api_ok){status=selection_error(e,400,"unsupported translation provider API type");goto done;}
    uint64_t ctx=vr_model_provider_positive_token(yyjson_obj_get(root,"context_window"));
    uint64_t output=vr_model_provider_positive_token(yyjson_obj_get(root,"max_output_tokens"));
    if(ctx&&output>=ctx){status=selection_error(e,400,"model maximum output must fit into context");goto done;}
    if(!credentialless)goto done;
    yyjson_val *catalog=yyjson_obj_get(root,"catalog"),*providers=yyjson_obj_get(catalog,"providers"),*entry=yyjson_arr_get(providers,0);
    yyjson_val *base=yyjson_obj_get(entry,"base_url");
    if(!yyjson_is_obj(catalog)||!yyjson_is_arr(providers)||yyjson_arr_size(providers)!=1||
       yyjson_obj_get(entry,"api_key_enc")||!strict_base(yyjson_get_str(base),yyjson_get_len(base)))goto done;
    if(!vr_model_provider_resolve(yyjson_doc_get_root(profile),catalog,provider,model,&resolved,e)||
       resolved.api_key||resolved.api_key_length)goto done;
    status=200;
done:
    if(!current(o,db,cancel))status=0;
    vr_model_provider_clear(&resolved);yyjson_doc_free(meta);yyjson_doc_free(profile);
    free(provider);free(model);vr_db_result_free(r);return status;
}

static bool patch_readback(vr_v2_settings_read_owner *o,vr_db_pool *db,const atomic_bool *cancel,
    const section *s,vr_v2_settings_read_result *out,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;buffer body={0};bool ok=false;
    if(!current(o,db,cancel)||!atomic_load(&o->acknowledged)||!vr_db_transaction_begin(db,&tx,e)||
       !command(tx,"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY",e)||
       !command(tx,"SET LOCAL statement_timeout='3s'",e)||!command(tx,"SET LOCAL lock_timeout='250ms'",e)||
       !fence(tx,o,db,cancel,e)||!vr_db_transaction_query(tx,
       "SELECT version::text," DIGEST("value_json") " FROM app_settings WHERE key=$1",1,(const char *const[]){s->key},&r,e)||
       !proof(r,o->acknowledged_version,o->expected_digest)||!current_view(tx,s,&body,e)||!fence(tx,o,db,cancel,e))goto done;
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok||!current(o,db,cancel)){ok=false;goto done;}
    out->state=VR_V2_SETTINGS_PATCHED;out->status=200;out->body=body.p;out->length=body.n;body.p=NULL;
done:
    vr_db_result_free(r);free(body.p);
    if(tx){atomic_store(&o->tainted,true);vr_db_transaction_rollback(tx);}
    return ok;
}
bool vr_v2_settings_patch(vr_v2_settings_read_owner *o,vr_db_pool *db,
    const atomic_bool *cancel,vr_v2_settings_read_result *out,vr_error *e){
    if(!current(o,db,cancel)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"native V2 settings patch owner not qualified");return false;
    }
    if(!out||out->state!=VR_V2_SETTINGS_HELD||out->status||out->length||out->body||out->mutation_attempted||out->commit_acknowledged||
       !e||!o->patch||o->list||atomic_load(&o->acknowledged)||!name(o->database)||!name(o->role)||
       !digits(o->system_id,sizeof(o->system_id))||!hex64(o->marker)||o->section_length>SECTION_CAP||
       o->section[o->section_length]||memchr(o->section,0,o->section_length)||!o->patch_value||!o->patch_length||
       o->patch_length>PATCH_CAP||o->patch_value[o->patch_length]||memchr(o->patch_value,0,o->patch_length))return false;
    bool unused=false;if(!atomic_compare_exchange_strong(&o->consumed,&unused,true))return false;
    const section *s=NULL;
    for(size_t i=0;i<SECTION_COUNT;i++)if(o->section_length==strlen(sections[i].section)&&
       !memcmp(o->section,sections[i].section,o->section_length)){s=&sections[i];break;}
    if(!s){vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"settings section is not supported by v2");
        out->state=VR_V2_SETTINGS_INVALID;out->status=400;return true;}
    /* B215 is the separate protected rag mutation; never duplicate its
     * owner or semantics in this generic non-rag controller. */
    if(!strcmp(s->section,"rag"))goto held;
    bool needs_model=false;unsigned validation=validate_patch(o,s,&needs_model,e);
    if(validation==400){out->state=VR_V2_SETTINGS_INVALID;out->status=400;return true;}
    if(validation!=200)goto held;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,existed=false;int32_t actual=0;
    char lock[128];int n=snprintf(lock,sizeof(lock),"app.settings:%s",s->key);
    if(n<=0||(size_t)n>=sizeof(lock))goto done;
    if(!vr_db_transaction_begin(db,&tx,e)||!command(tx,"SET LOCAL statement_timeout='3s'",e)||
       !command(tx,"SET LOCAL lock_timeout='250ms'",e)||!fence(tx,o,db,cancel,e)||
       !vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1::text,0))",
        1,(const char *const[]){lock},&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,patch_lock_sql,2,(const char *const[]){s->key,o->patch_value},&r,e)||!shape(r,1,3))goto done;
    const char *ex=vr_db_result_value(r,0,0,NULL);
    if(!ex||(strcmp(ex,"true")&&strcmp(ex,"false"))||!version(vr_db_result_value(r,0,1,NULL),&actual)||
       !copy_digest(r,2,o->expected_digest))goto done;
    existed=!strcmp(ex,"true");
    if(actual!=o->expected_version){
        if(fence(tx,o,db,cancel,e)){
            vr_error_set(e,VR_ERROR_CONFLICT,"settings version changed from %" PRId32 " to %" PRId32 "; reload before saving",o->expected_version,actual);
            out->state=VR_V2_SETTINGS_CONFLICT;out->status=409;ok=true;
        }
        goto done;
    }
    if(actual==INT32_MAX||(!existed&&actual!=0)||!fence(tx,o,db,cancel,e))goto done;
    if(needs_model){
        unsigned selected_status=check_selection(tx,o,db,cancel,e);
        if(selected_status==400||selected_status==404){
            out->state=selected_status==400?VR_V2_SETTINGS_INVALID:VR_V2_SETTINGS_NOT_FOUND;
            out->status=selected_status;ok=true;goto done;
        }
        if(selected_status!=200||!fence(tx,o,db,cancel,e))goto done;
    }
    char old_version[16];n=snprintf(old_version,sizeof(old_version),"%" PRId32,actual);if(n<=0||(size_t)n>=sizeof(old_version))goto done;
    vr_db_result_free(r);r=NULL;
    out->mutation_attempted=true;out->state=VR_V2_SETTINGS_PATCH_UNKNOWN;
    bool changed=existed?vr_db_transaction_query(tx,patch_update_sql,4,
        (const char *const[]){s->key,o->patch_value,old_version,o->expected_digest},&r,e):
        vr_db_transaction_query(tx,patch_insert_sql,3,(const char *const[]){s->key,o->patch_value,o->expected_digest},&r,e);
    if(!changed)goto done;
    /* Successful command with zero returned rows proves no row changed.
     * Rust drops the transaction and reports a concurrency conflict.
     * A malformed result or lost acknowledgement is never this branch. */
    if(shape(r,0,2)){
        if(fence(tx,o,db,cancel,e)){
            vr_error_set(e,VR_ERROR_CONFLICT,"settings changed concurrently; reload before saving");
            out->state=VR_V2_SETTINGS_CONFLICT;out->status=409;ok=true;
        }
        goto done;
    }
    if(!proof(r,actual+1,o->expected_digest)||!fence(tx,o,db,cancel,e))goto done;
    bool ack=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ack){atomic_store(&o->tainted,true);goto done;}
    o->acknowledged_version=actual+1;atomic_store(&o->acknowledged,true);
    out->state=VR_V2_SETTINGS_PATCH_ACK_HELD;out->commit_acknowledged=true;
    if(current(o,db,cancel))ok=patch_readback(o,db,cancel,s,out,e);
done:
    vr_db_result_free(r);
    if(tx){vr_db_transaction_rollback(tx);if(!ok||out->mutation_attempted)atomic_store(&o->tainted,true);}
    if(!ok&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"native V2 settings patch held");
    return ok;
held:
    vr_error_set(e,VR_ERROR_UNAVAILABLE,"native V2 settings patch branch held");return false;
}
