#include "videoroll/v2_external_complete_draft.h"
#include "videoroll/storage.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define BODY_MAX (1024U*1024U)
#define SNAP_MAX (4U*1024U*1024U)

struct vr_v2_external_complete_owner {
    vr_db_pool *db;const atomic_bool *cancel;
    char job_id[37],system_id[32],marker[128];
    const char *ticket,*result;size_t ticket_len,result_len;
    bool private_db,sole_client,used,attempt_active,commit_acknowledged;
    char task_id[37],flow_id[37],job_event[37],flow_event[37],attempted_stage[16];
    char *retained_ticket,*retained_result,*job_before,*flow_before,*task_before,*siblings_before;
    char recovery_asset[37];
    char *recovery_proof,*assets_before;
    /* Future owner binds the original environment selection, including
     * absence vs empty value. No owner can be minted in this draft. */
    bool backend_selection_owned,backend_present,next_conflict;
    const char *selected_backend;size_t selected_backend_len;
    char next_id[37],generation[16],next_key[128],next_stage[16];char *next_before;
    bool compat_present,compat_no_speech;char *compat_before,*compat_projected;
    char render_execution[37],render_asset[37];char *render_key,*render_before,*object_before,*refs_before;
};
static vr_v2_external_complete_owner *registered=NULL;

static unsigned int fail(vr_error *e,unsigned int status,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return status;
}
static bool uuid(const char *s,char out[37]){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36U;++i){char c=s[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(c>='A'&&c<='F')c=(char)(c+'a'-'A');
        else if(!((c>='a'&&c<='f')||(c>='0'&&c<='9')))return false;
        out[i]=c;
    }out[36]='\0';return true;
}
static bool auth(vr_db_pool *db,const vr_v2_external_complete_owner *a,const char *id,const atomic_bool *cancel){
    return a&&a==registered&&db&&a->db==db&&cancel&&a->cancel==cancel&&!atomic_load(cancel)&&
        a->private_db&&a->sole_client&&memchr(a->job_id,0,sizeof(a->job_id))&&!strcmp(a->job_id,id)&&
        memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0];
}
static bool rows(vr_db_result *r,size_t n,size_t cols){
    return r&&vr_db_result_type(r)==VR_DB_RESULT_ROWS&&vr_db_result_rows(r)==n&&vr_db_result_columns(r)==cols;
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,bool one,vr_error *e){
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&r&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND&&
        (!one||(vr_db_result_affected_rows(r,&changed)&&changed==1UL));vr_db_result_free(r);return ok;
}
static bool predicate(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);
    const char *v=ok&&rows(r,1,1)?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_v2_external_complete_owner *a,vr_error *e){
    return predicate(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
        " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
        " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b234.synthetic.external_complete' AND value_json=to_jsonb($2::text))"
        " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
        " AND backend_type='client backend' AND pid<>pg_backend_pid())",
        2,(const char *const[]){a->system_id,a->marker},e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,const vr_v2_external_complete_owner *a,
                  const char *id,const atomic_bool *cancel,vr_error *e){
    return auth(db,a,id,cancel)&&vr_db_transaction_begin(db,tx,e)&&
        command(*tx,"SET LOCAL statement_timeout='1000ms'",0,NULL,false,e)&&
        command(*tx,"SET LOCAL lock_timeout='250ms'",0,NULL,false,e)&&identity(*tx,a,e)&&auth(db,a,id,cancel);
}
static char *copy(const char *v,size_t n){if(!v)return NULL;char *s=malloc(n+1U);if(s){memcpy(s,v,n);s[n]=0;}return s;}
static char *snapshot(vr_db_result *r,size_t col){size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);return v&&n&&n<=SNAP_MAX?copy(v,n):NULL;}
static void release(vr_v2_external_complete_owner *a){
    free(a->retained_ticket);a->retained_ticket=NULL;free(a->retained_result);a->retained_result=NULL;
    free(a->job_before);a->job_before=NULL;free(a->flow_before);a->flow_before=NULL;
    free(a->task_before);a->task_before=NULL;free(a->siblings_before);a->siblings_before=NULL;
    free(a->recovery_proof);a->recovery_proof=NULL;free(a->assets_before);a->assets_before=NULL;
    free(a->next_before);a->next_before=NULL;
    free(a->compat_before);a->compat_before=NULL;free(a->compat_projected);a->compat_projected=NULL;
    free(a->render_key);a->render_key=NULL;free(a->render_before);a->render_before=NULL;
    free(a->object_before);a->object_before=NULL;free(a->refs_before);a->refs_before=NULL;
}
static bool exact(const char *a,size_t n,const char *b,size_t m){return a&&b&&n==m&&!memcmp(a,b,n);}
static bool known_stage(const char *v){
    return v&&(!strcmp(v,"download")||!strcmp(v,"subtitle")||!strcmp(v,"render")||!strcmp(v,"dubbing")||!strcmp(v,"publish")||!strcmp(v,"cleanup"));
}

/* Typed bounded serde Value subset. JSONB equality alone equates 1 and
 * 1.0, unlike serde_json::Number. Parse raw numbers to distinguish kinds
 * and lexical -0 (Rust real zero); finite real qualification is limited to
 * exact binary half-integers in fixed decimal syntax. Other numeric
 * forms are held, never falsely called equal or conflicting. */
typedef enum {NUM_U,NUM_I,NUM_F} number_kind;
typedef struct {number_kind kind;uint64_t mag;double real;} number;
static bool parse_number(yyjson_val *v,number *out){
    if(!yyjson_is_raw(v))return false;
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0;
    if(!s||!n)return false;bool neg=s[i]=='-';if(neg)++i;
    uint64_t mag=0;size_t digits=0;
    while(i<n&&s[i]>='0'&&s[i]<='9'){
        unsigned x=(unsigned)(s[i++]-'0');if(mag>(UINT64_MAX-x)/10U)return false;mag=mag*10U+x;++digits;
    }
    if(!digits)return false;
    if(i==n){
        if(neg&&mag==0){*out=(number){.kind=NUM_F,.real=-0.0};return true;}
        if(neg&&mag>UINT64_C(9223372036854775808))return false;
        *out=(number){.kind=neg?NUM_I:NUM_U,.mag=mag};return true;
    }
    if(s[i++]!='.'||i==n||mag>UINT64_C(2251799813685247)||(s[i]!='0'&&s[i]!='5'))return false;
    double frac=s[i++]=='5'?0.5:0.0;
    while(i<n&&s[i]=='0')++i;
    if(i!=n)return false;
    double x=(double)mag+frac;*out=(number){.kind=NUM_F,.real=neg?-x:x};return true;
}
static yyjson_val *last_key(yyjson_val *obj,yyjson_val *key){
    yyjson_val *k,*v,*result=NULL;size_t i,n;
    if(!yyjson_is_obj(obj)||!yyjson_is_str(key))return NULL;
    yyjson_obj_foreach(obj,i,n,k,v){
        if(yyjson_get_len(k)==yyjson_get_len(key)&&!memcmp(yyjson_get_str(k),yyjson_get_str(key),yyjson_get_len(k)))result=v;
    }return result;
}
static bool qualify(yyjson_val *v,size_t depth,size_t *budget){
    if(!v||depth>96U||!*budget)return false;--*budget;
    if(yyjson_is_raw(v)){number n;return parse_number(v,&n);}
    if(yyjson_is_str(v))return !memchr(yyjson_get_str(v),0,yyjson_get_len(v));
    if(yyjson_is_null(v)||yyjson_is_bool(v))return true;
    yyjson_val *k,*x;size_t i,n;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>512U)return false;
        yyjson_obj_foreach(v,i,n,k,x)if(!qualify(k,depth+1U,budget)||!qualify(x,depth+1U,budget))return false;
        return true;
    }
    if(yyjson_is_arr(v)){yyjson_arr_foreach(v,i,n,x)if(!qualify(x,depth+1U,budget))return false;return true;}
    return false;
}
static bool value_equal(yyjson_val *a,yyjson_val *b){
    if(!a||!b||yyjson_get_type(a)!=yyjson_get_type(b))return false;
    if(yyjson_is_raw(a)){number x,y;if(!parse_number(a,&x)||!parse_number(b,&y)||x.kind!=y.kind)return false;
        return x.kind==NUM_F?x.real==y.real:x.mag==y.mag;}
    yyjson_val *k,*v;size_t i,n;
    if(yyjson_is_obj(a)){
        size_t na=0,nb=0;yyjson_obj_foreach(a,i,n,k,v){if(last_key(a,k)!=v)continue;++na;if(!value_equal(v,last_key(b,k)))return false;}
        yyjson_obj_foreach(b,i,n,k,v)if(last_key(b,k)==v)++nb;return na==nb;
    }
    if(yyjson_is_arr(a)){if(yyjson_arr_size(a)!=yyjson_arr_size(b))return false;
        yyjson_arr_foreach(a,i,n,v)if(!value_equal(v,yyjson_arr_get(b,i)))return false;return true;}
    return yyjson_equals(a,b);
}
static yyjson_doc *typed_doc(const char *s,size_t n){
    if(!s||!n||n>BODY_MAX||memchr(s,0,n))return NULL;
    yyjson_doc *d=yyjson_read(s,n,YYJSON_READ_NUMBER_AS_RAW);size_t budget=32768U;
    if(!d||!qualify(yyjson_doc_get_root(d),0,&budget)){yyjson_doc_free(d);return NULL;}
    return d;
}
static yyjson_mut_val *typed_copy(yyjson_mut_doc *d,yyjson_val *v){
    if(yyjson_is_raw(v)){
        number n;if(!parse_number(v,&n))return NULL;
        if(n.kind==NUM_U)return yyjson_mut_uint(d,n.mag);
        if(n.kind==NUM_F)return yyjson_mut_real(d,n.real);
        return yyjson_mut_sint(d,n.mag==UINT64_C(9223372036854775808)?INT64_MIN:-(int64_t)n.mag);
    }
    if(yyjson_is_null(v))return yyjson_mut_null(d);
    if(yyjson_is_bool(v))return yyjson_mut_bool(d,yyjson_get_bool(v));
    if(yyjson_is_str(v))return yyjson_mut_strncpy(d,yyjson_get_str(v),yyjson_get_len(v));
    yyjson_val *k,*x;size_t i,n;
    if(yyjson_is_obj(v)){
        yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
        yyjson_obj_foreach(v,i,n,k,x){if(last_key(v,k)!=x)continue;
            yyjson_mut_val *key=typed_copy(d,k),*item=typed_copy(d,x);if(!key||!item||!yyjson_mut_obj_add(o,key,item))return NULL;
        }return o;
    }
    if(yyjson_is_arr(v)){yyjson_mut_val *a=yyjson_mut_arr(d);if(!a)return NULL;
        yyjson_arr_foreach(v,i,n,x){yyjson_mut_val *item=typed_copy(d,x);if(!item||!yyjson_mut_arr_append(a,item))return NULL;}return a;}
    return NULL;
}
static char *canonical(yyjson_doc *d,size_t *n){
    yyjson_mut_doc *m=yyjson_mut_doc_new(NULL);if(!m)return NULL;
    yyjson_mut_val *root=typed_copy(m,yyjson_doc_get_root(d));char *s=NULL;
    if(root){yyjson_mut_doc_set_root(m,root);s=yyjson_mut_write(m,0,n);}
    yyjson_mut_doc_free(m);if(s&&*n>BODY_MAX){free(s);return NULL;}return s;
}
#define JOB_PRE "(to_jsonb(j)-'status'-'result_json'-'last_error'-'lease_token'-'lease_until'-'finished_at'-'updated_at')"
#define FLOW_PRE "(to_jsonb(w)-'state'-'updated_at')"
#define SIBLINGS "SELECT COALESCE(jsonb_agg(data ORDER BY id),'[]'::jsonb)::text FROM" \
    " (SELECT o.id,to_jsonb(o) AS data FROM operation_inbox o WHERE o.workflow_id=$2::uuid AND o.id<>$1::uuid ORDER BY o.id LIMIT 501) AS others"

/* Recovery qualification mirrors the historical durable asset identity
 * admission, not the running-lease worker or any filesystem proof. Only
 * an actual caller-bound receipt is compared; no asset/result is minted. */
#define TASK_PRE "(to_jsonb(t)-'status'-'error_code'-'error_message'-'updated_at')"
#define ASSETS "SELECT COALESCE(jsonb_agg(data ORDER BY id),'[]'::jsonb)::text FROM" \
    " (SELECT a.id,to_jsonb(a) AS data FROM assets a WHERE a.task_id=$1::uuid ORDER BY a.id LIMIT 501) AS originals"
static yyjson_val *field(yyjson_val *obj,const char *name){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_val *k,*v,*got=NULL;size_t i,n,z=strlen(name);
    yyjson_obj_foreach(obj,i,n,k,v)if(yyjson_get_len(k)==z&&!memcmp(yyjson_get_str(k),name,z))got=v;
    return got;
}
typedef enum {RECOVERY_HELD,RECOVERY_MATCH,RECOVERY_MISMATCH} recovery_state;
static recovery_state recovery_qualify(vr_db_transaction *tx,vr_v2_external_complete_owner *a,
                                       const char *task,yyjson_doc *proof,yyjson_doc *receipt,vr_error *e){
    yyjson_val *p=yyjson_doc_get_root(proof),*r=yyjson_doc_get_root(receipt);
    yyjson_val *aid=field(p,"asset_id"),*key=field(p,"storage_key"),*sha=field(p,"sha256"),
        *bytes=field(p,"size_bytes"),*video=field(p,"video_id");
    number size;char asset[37],prefix[64],byte_text[32];
    if(!yyjson_is_str(aid)||!uuid(yyjson_get_str(aid),asset)||!yyjson_is_str(key)||
       !yyjson_is_str(sha)||!yyjson_is_str(video)||!parse_number(bytes,&size)||size.kind!=NUM_U||
       size.mag==0U||size.mag>(uint64_t)INT64_MAX)return RECOVERY_HELD;
    const char *storage_key=yyjson_get_str(key),*hash=yyjson_get_str(sha);
    size_t key_len=yyjson_get_len(key);
    int plen=snprintf(prefix,sizeof(prefix),"v2/raw/%s/",task);
    if(plen<0||(size_t)plen>=sizeof(prefix)||key_len<=(size_t)plen||
       memcmp(storage_key,prefix,(size_t)plen)||!vr_storage_key_valid(storage_key,key_len)||
       yyjson_get_len(sha)!=64U)return RECOVERY_HELD;
    for(size_t i=0;i<64U;++i)
        if(!((hash[i]>='0'&&hash[i]<='9')||(hash[i]>='a'&&hash[i]<='f')))return RECOVERY_HELD;
    /* Format the already qualified positive i64 without coercing a real. */
    int bn=snprintf(byte_text,sizeof(byte_text),"%llu",(unsigned long long)size.mag);
    if(bn<0||(size_t)bn>=sizeof(byte_text))return RECOVERY_HELD;
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM"
        " (SELECT id,storage_key,sha256,size_bytes FROM assets WHERE task_id=$1::uuid AND kind='video_raw'::asset_kind"
        " ORDER BY created_at DESC,id DESC LIMIT 1) AS latest"
        " WHERE id=$2::uuid AND storage_key=$3::text AND lower(sha256)=$4::text AND size_bytes=$5::bigint)",
        5,(const char *const[]){task,asset,storage_key,hash,byte_text},e))return RECOVERY_HELD;
    /* Exact serde Value equality, including integer vs real and strings.
     * Missing receipt fields are a known mismatch only after typed proof
     * and private asset qualification; unsupported numerics hold earlier. */
    if(!value_equal(field(r,"storage_key"),key)||!value_equal(field(r,"sha256"),sha)||
       !value_equal(field(r,"size_bytes"),bytes))return RECOVERY_MISMATCH;
    if(!predicate(tx,"SELECT count(*)<=500 AND COALESCE(sum(octet_length(to_jsonb(a)::text)),0)<=4194304"
        " FROM assets a WHERE a.task_id=$1::uuid",1,(const char *const[]){task},e))return RECOVERY_HELD;
    vr_db_result *row=NULL;
    bool ok=vr_db_transaction_query(tx,ASSETS,1,(const char *const[]){task},&row,e)&&rows(row,1,1)&&
        (a->assets_before=snapshot(row,0));
    vr_db_result_free(row);
    if(!ok)return RECOVERY_HELD;
    memcpy(a->recovery_asset,asset,37U);return RECOVERY_MATCH;
}

/* Rust echo_selected() compares the actual environment string exactly
 * to "index-echo". No case folding, fallback, or policy inference. */
static bool backend_matches(const vr_v2_external_complete_owner *a){
    if(!a->backend_selection_owned)return false;
    const char *v=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if(a->backend_present){
        return v&&a->selected_backend&&strlen(v)==a->selected_backend_len&&
            !memcmp(v,a->selected_backend,a->selected_backend_len);
    }
    return v==NULL&&a->selected_backend==NULL&&a->selected_backend_len==0U;
}
#define FLOW_ADVANCE "(to_jsonb(w)-'current_stage'-'updated_at')"
static bool ordinary_non_echo(const vr_v2_external_complete_owner *a){
    return backend_matches(a)&&(!a->backend_present||strcmp(a->selected_backend,"index-echo")!=0);
}
static bool subtitle_no_dynamic(const vr_v2_external_complete_owner *a,yyjson_doc *config){
    if(!backend_matches(a)||!config)return false;
    yyjson_val *root=yyjson_doc_get_root(config);
    /* Rust exact Value: only Boolean true flags; exclusion key presence
     * includes JSON null. Nonobjects have no string key. */
    return (a->backend_present&&!strcmp(a->selected_backend,"index-echo"))||
        yyjson_is_true(field(root,"parallel_echo"))||yyjson_is_true(field(root,"parallel_youdub"))||
        field(root,"after_render_publish")||field(root,"bilibili_direct_v1")||field(root,"auto_publish_dubbing_job_id");
}
#define ADVANCE_SIBLINGS "SELECT COALESCE(jsonb_agg(data ORDER BY id),'[]'::jsonb)::text FROM" \
    " (SELECT o.id,to_jsonb(o) AS data FROM operation_inbox o WHERE o.workflow_id=$2::uuid" \
    " AND o.id<>$1::uuid AND o.operation_key<>$3::text ORDER BY o.id LIMIT 501) AS originals"

/* Rust insert_job idempotency is operation_key, not row state. Preserve
 * even a preexisting foreign/nonpending row rather than repairing it. */
static bool prepare_advance(vr_db_transaction *tx,vr_v2_external_complete_owner *a,
    const char *id,const char *flow,const char *task,const char *generation,const char *next,bool backend_required,vr_error *e){
    vr_db_result *r=NULL;bool ok=false;
    if((backend_required&&!backend_matches(a))||(strcmp(next,"subtitle")&&strcmp(next,"render")&&strcmp(next,"dubbing")))return false;
    int keylen=snprintf(a->next_key,sizeof(a->next_key),"vr2:%s:%s:%s",flow,next,generation);
    if(keylen<0||(size_t)keylen>=sizeof(a->next_key))return false;
    memcpy(a->next_stage,next,strlen(next)+1U);
    if(!vr_db_transaction_query(tx,"SELECT gen_random_uuid()::text",0,NULL,&r,e)||!rows(r,1,1)||
        !uuid(vr_db_result_value(r,0,0,NULL),a->next_id))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(to_jsonb(o)::text)<=4194304 THEN to_jsonb(o)::text END"
        " FROM operation_inbox o WHERE o.operation_key=$1::text",1,(const char *const[]){a->next_key},&r,e))goto done;
    if(rows(r,1,1)){
        if(!(a->next_before=snapshot(r,0)))goto done;a->next_conflict=true;
    }else if(!rows(r,0,1))goto done;
    vr_db_result_free(r);r=NULL;
    if(!predicate(tx,"SELECT count(*)<=500 AND COALESCE(sum(octet_length(to_jsonb(a)::text)),0)<=4194304"
        " FROM assets a WHERE a.task_id=$1::uuid",1,(const char *const[]){task},e)||
        !vr_db_transaction_query(tx,ASSETS,1,(const char *const[]){task},&r,e)||!rows(r,1,1)||
        !(a->assets_before=snapshot(r,0)))goto done;
    vr_db_result_free(r);r=NULL;
    if(!predicate(tx,"SELECT count(*)<=500 AND COALESCE(sum(octet_length(to_jsonb(o)::text)),0)<=4194304"
        " FROM operation_inbox o WHERE o.workflow_id=$2::uuid AND o.id<>$1::uuid AND o.operation_key<>$3::text",
        3,(const char *const[]){id,flow,a->next_key},e)||
        !vr_db_transaction_query(tx,ADVANCE_SIBLINGS,3,(const char *const[]){id,flow,a->next_key},&r,e)||
        !rows(r,1,1)||!(a->siblings_before=snapshot(r,0)))goto done;
    memcpy(a->generation,generation,strlen(generation)+1U);ok=!backend_required||backend_matches(a);
done:vr_db_result_free(r);return ok;
}

static bool settle_advance(vr_db_transaction *tx,vr_db_pool *db,vr_v2_external_complete_owner *a,
    const char *id,const char *flow,const char *task,const atomic_bool *cancel,bool backend_required,vr_error *e){
    vr_db_result *r=NULL;unsigned long changed=0;
    if((backend_required&&!backend_matches(a))||!identity(tx,a,e)||!auth(db,a,id,cancel))return false;
    bool ok=vr_db_transaction_query(tx,
        "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
        " VALUES($1::uuid,$2::uuid,$3::uuid,$4::text,$5::integer,$6::text,'{}'::jsonb,5,'rust-v2') ON CONFLICT(operation_key) DO NOTHING",
        6,(const char *const[]){a->next_id,flow,task,a->next_stage,a->generation,a->next_key},&r,e)&&
        vr_db_result_affected_rows(r,&changed)&&changed==(a->next_conflict?0UL:1UL);
    vr_db_result_free(r);
    if(!ok||(backend_required&&!backend_matches(a))||!identity(tx,a,e)||!auth(db,a,id,cancel)||
        !command(tx,"UPDATE vr2_workflows SET current_stage=$2::text,updated_at=now() WHERE id=$1::uuid",
        2,(const char *const[]){flow,a->next_stage},true,e))return false;
    if(a->next_conflict){
        if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox o WHERE o.operation_key=$1::text AND to_jsonb(o)=$2::jsonb)",
            2,(const char *const[]){a->next_key,a->next_before},e))return false;
    }else if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox o WHERE o.id=$1::uuid AND o.operation_key=$2::text"
        " AND o.workflow_id=$3::uuid AND o.task_id=$4::uuid AND o.stage=$5::text AND o.generation=$6::integer"
        " AND o.runtime_engine='rust-v2' AND o.status='pending' AND o.request_json='{}'::jsonb AND o.max_attempts=5"
        " AND o.attempt_count=0 AND o.result_json IS NULL AND o.lease_token IS NULL AND o.lease_until IS NULL"
        " AND o.available_at=now() AND o.created_at=now() AND o.updated_at=now())",
        6,(const char *const[]){a->next_id,a->next_key,flow,task,a->next_stage,a->generation},e))return false;
    return predicate(tx,"SELECT (" ADVANCE_SIBLINGS ")::jsonb=$4::jsonb",
        4,(const char *const[]){id,flow,a->next_key,a->siblings_before},e)&&
        predicate(tx,"SELECT (" ASSETS ")::jsonb=$2::jsonb",2,(const char *const[]){task,a->assets_before},e)&&
        (!backend_required||backend_matches(a));
}

/* Exact optional original subtitle_jobs compatibility row. Preserve all
 * other fields and the original jsonb_set expression, even odd artifacts
 * values. A matching row may be absent; SQL UPDATE rowcount zero is valid. */
#define COMPAT_PRE "(to_jsonb(s)-'status'-'progress'-'error_message'-'request_json'-'lease_owner'-'lease_until'-'heartbeat_at'-'updated_at')"
#define COMPAT_JSON "jsonb_set(s.request_json,'{artifacts}',COALESCE(s.request_json->'artifacts','{}'::jsonb)" \
    "||CASE WHEN $2::boolean THEN '{\"no_speech_detected\":true}'::jsonb ELSE '{}'::jsonb END)"
static bool prepare_compat(vr_db_transaction *tx,vr_v2_external_complete_owner *a,const char *id,yyjson_doc *incoming,vr_error *e){
    vr_db_result *r=NULL;
    a->compat_no_speech=yyjson_is_true(field(yyjson_doc_get_root(incoming),"no_speech"));
    bool ok=vr_db_transaction_query(tx,
        "SELECT CASE WHEN octet_length(" COMPAT_PRE "::text)<=4194304 THEN " COMPAT_PRE "::text END,"
        " CASE WHEN octet_length((" COMPAT_JSON ")::text)<=4194304 THEN (" COMPAT_JSON ")::text END"
        " FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id WHERE j.id=$1::uuid AND s.operation_key=j.operation_key FOR UPDATE OF s",
        2,(const char *const[]){id,a->compat_no_speech?"true":"false"},&r,e);
    if(ok&&rows(r,1,2)){
        a->compat_present=true;a->compat_before=snapshot(r,0);a->compat_projected=snapshot(r,1);
        ok=a->compat_before&&a->compat_projected;
    }else ok=ok&&rows(r,0,2);
    vr_db_result_free(r);return ok;
}
static bool mutate_compat(vr_db_transaction *tx,const vr_v2_external_complete_owner *a,const char *id,vr_error *e){
    vr_db_result *r=NULL;unsigned long changed=0;
    bool ok=vr_db_transaction_query(tx,"UPDATE subtitle_jobs s SET status='succeeded',progress=100,error_message=NULL,"
        " request_json=" COMPAT_JSON ",lease_owner=NULL,lease_until=NULL,heartbeat_at=NULL,updated_at=now()"
        " FROM vr2_jobs j WHERE s.id=$1::uuid AND j.id=s.id AND s.operation_key=j.operation_key",
        2,(const char *const[]){id,a->compat_no_speech?"true":"false"},&r,e)&&
        vr_db_result_affected_rows(r,&changed)&&changed==(a->compat_present?1UL:0UL);
    vr_db_result_free(r);return ok;
}
static bool verify_compat(vr_db_transaction *tx,const vr_v2_external_complete_owner *a,const char *id,vr_error *e){
    if(!a->compat_present)return predicate(tx,"SELECT NOT EXISTS(SELECT 1 FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id"
        " WHERE j.id=$1::uuid AND s.operation_key=j.operation_key)",1,(const char *const[]){id},e);
    return predicate(tx,"SELECT EXISTS(SELECT 1 FROM subtitle_jobs s JOIN vr2_jobs j ON j.id=s.id"
        " WHERE j.id=$1::uuid AND s.operation_key=j.operation_key AND s.status::text='succeeded' AND s.progress=100"
        " AND s.error_message IS NULL AND s.lease_owner IS NULL AND s.lease_until IS NULL AND s.heartbeat_at IS NULL"
        " AND s.updated_at=now() AND " COMPAT_PRE "=$2::jsonb AND s.request_json=$3::jsonb)",
        3,(const char *const[]){id,a->compat_before,a->compat_projected},e);
}

/* Already-completed exact ordinary Render receipt only. The original
 * renderer's live verification happened before durable output_json;
 * no live file or worker validation is performed by this callback.
 * Hold noop, P2, legacy reconstructed/retired receipt, parallel publish. */
#define RENDER_REFS "SELECT COALESCE(jsonb_agg(data ORDER BY owner_type,owner_id,role),'[]'::jsonb)::text FROM" \
    " (SELECT r.owner_type,r.owner_id,r.role,to_jsonb(r) AS data FROM storage_object_refs r" \
    " WHERE r.storage_key=$1::text ORDER BY r.owner_type,r.owner_id,r.role LIMIT 501) AS originals"
static bool render_qualify(vr_db_transaction *tx,vr_v2_external_complete_owner *a,
    const char *id,const char *flow,const char *task,const char *ticket,size_t ticket_len,
    yyjson_doc *incoming,yyjson_doc *config,vr_error *e){
    yyjson_val *cfg=yyjson_doc_get_root(config),*receipt=yyjson_doc_get_root(incoming);
    if(yyjson_is_true(field(cfg,"parallel_echo"))||yyjson_is_true(field(cfg,"parallel_youdub"))||
        !yyjson_is_obj(receipt))return false;
    yyjson_val *execution=field(receipt,"remote_execution_id"),*asset=field(receipt,"asset_id"),
        *key=field(receipt,"storage_key"),*mode=field(receipt,"mode"),*completed=field(receipt,"remote_completed");
    char execution_id[37],asset_id[37],expected[128],legacy[128];
    if(!yyjson_is_str(execution)||!uuid(yyjson_get_str(execution),execution_id)||
        strcmp(yyjson_get_str(execution),execution_id)||!exact(ticket,ticket_len,execution_id,36U)||
        !yyjson_is_str(asset)||!uuid(yyjson_get_str(asset),asset_id)||strcmp(yyjson_get_str(asset),asset_id)||
        !yyjson_is_str(key)||!yyjson_is_str(mode)||!yyjson_is_true(completed))return false;
    /* Exactly five Value fields; duplicate raw keys have original last-wins
     * semantics but extra members must not be treated as a known receipt. */
    size_t i,n,count=0;yyjson_val *k,*v;
    yyjson_obj_foreach(receipt,i,n,k,v)if(last_key(receipt,k)==v)++count;
    if(count!=5U)return false;
    const char *kind=yyjson_get_str(mode),*storage_key=yyjson_get_str(key);
    if(strcmp(kind,"burn_in")&&strcmp(kind,"soft_sub"))return false;
    int m=snprintf(expected,sizeof(expected),"v2/render/%s/remote-%s.%s",task,execution_id,
        !strcmp(kind,"soft_sub")?"mkv":"mp4");
    int l=snprintf(legacy,sizeof(legacy),"v2/render/%s/remote-%s.mp4",task,execution_id);
    if(m<0||(size_t)m>=sizeof(expected)||l<0||(size_t)l>=sizeof(legacy)||
        (strcmp(storage_key,expected)&&(strcmp(kind,"soft_sub")||strcmp(storage_key,legacy)))||
        !vr_storage_key_valid(storage_key,yyjson_get_len(key)))return false;
    vr_db_result *row=NULL;bool ok=false;yyjson_doc *saved=NULL;
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(e.output_json::text)<=1048576 THEN e.output_json::text END,"
        " CASE WHEN octet_length(to_jsonb(e)::text)<=4194304 THEN to_jsonb(e)::text END,"
        " CASE WHEN octet_length(to_jsonb(o)::text)<=4194304 THEN to_jsonb(o)::text END"
        " FROM render_executions e JOIN assets a ON a.id=e.uploaded_asset_id"
        " JOIN storage_objects o ON o.storage_key=a.storage_key WHERE e.id=$1::uuid"
        " AND e.job_id=$2::uuid AND e.workflow_id=$3::uuid AND e.task_id=$4::uuid AND e.runtime_engine='rust-v2'"
        " AND e.state='completed' AND e.progress=100 AND e.lease_until IS NULL AND e.finished_at IS NOT NULL"
        " AND e.worker_id IS NOT NULL AND e.fence_token IS NOT NULL AND e.mode=$5::text"
        " AND a.id=$6::uuid AND a.task_id=e.task_id AND a.kind='video_final'::asset_kind AND a.storage_key=$7::text"
        " AND a.sha256 ~ '^[0-9A-Fa-f]{64}$' AND a.size_bytes>0 AND o.state='live'"
        " AND o.checksum_sha256=a.sha256 AND o.size_bytes=a.size_bytes"
        " AND EXISTS(SELECT 1 FROM storage_object_refs r WHERE r.storage_key=a.storage_key"
        " AND r.owner_type='workflow' AND r.owner_id=e.workflow_id AND r.role='video_final')",
        7,(const char *const[]){execution_id,id,flow,task,kind,asset_id,storage_key},&row,e)||!rows(row,1,3))goto done;
    size_t bytes=0;const char *raw=vr_db_result_value(row,0,0,&bytes);
    saved=typed_doc(raw,bytes);
    if(!saved||!value_equal(yyjson_doc_get_root(saved),receipt))goto done;
    a->render_before=snapshot(row,1);a->object_before=snapshot(row,2);
    a->render_key=copy(storage_key,yyjson_get_len(key));
    if(!a->render_before||!a->object_before||!a->render_key)goto done;
    vr_db_result_free(row);row=NULL;
    if(!predicate(tx,"SELECT count(*)<=500 AND COALESCE(sum(octet_length(to_jsonb(r)::text)),0)<=4194304"
        " FROM storage_object_refs r WHERE r.storage_key=$1::text",1,(const char *const[]){storage_key},e)||
        !vr_db_transaction_query(tx,RENDER_REFS,1,(const char *const[]){storage_key},&row,e)||!rows(row,1,1)||
        !(a->refs_before=snapshot(row,0)))goto done;
    memcpy(a->render_execution,execution_id,37U);memcpy(a->render_asset,asset_id,37U);ok=true;
done:vr_db_result_free(row);yyjson_doc_free(saved);return ok;
}
static bool verify_render(vr_db_transaction *tx,const vr_v2_external_complete_owner *a,vr_error *e){
    return predicate(tx,"SELECT EXISTS(SELECT 1 FROM render_executions e WHERE e.id=$1::uuid"
        " AND e.uploaded_asset_id=$2::uuid AND to_jsonb(e)=$3::jsonb)"
        " AND EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=$4::text AND to_jsonb(o)=$5::jsonb)",
        5,(const char *const[]){a->render_execution,a->render_asset,a->render_before,a->render_key,a->object_before},e)&&
        predicate(tx,"SELECT (" RENDER_REFS ")::jsonb=$2::jsonb",2,(const char *const[]){a->render_key,a->refs_before},e);
}

unsigned int vr_v2_external_complete_draft(vr_db_pool *db,vr_v2_external_complete_owner *a,
    const char *job_id,const char *ticket,size_t ticket_len,const char *result,size_t result_len,
    const atomic_bool *cancel,vr_v2_external_complete_outcome *outcome,char **response,size_t *response_len,vr_error *e){
    char id[37],flow[37],task[37],stage[16],job_event[37],flow_event[37],generation[16];
    const char *v;size_t n=0,encoded_len=0;
    yyjson_doc *incoming=NULL,*stored=NULL,*config=NULL,*proof=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    unsigned int status=500U;bool replay=false,recovery=false,ordinary=false,subtitle=false,render=false,advance=false;
    if(!e)return 500U;
    if(!outcome||*outcome!=VR_V2_EXT_COMPLETE_HELD||!response||*response||!response_len||*response_len)
        return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"external complete output is not empty");
    if(!uuid(job_id,id))return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"invalid job UUID");
    if(!auth(db,a,id,cancel)||a->used||a->attempt_active||a->retained_ticket||a->retained_result||
        a->job_before||a->flow_before||a->task_before||a->siblings_before||a->recovery_proof||a->assets_before||a->next_before||a->compat_before||a->compat_projected||a->render_key||a->render_before||a->object_before||a->refs_before||
        !exact(ticket,ticket_len,a->ticket,a->ticket_len)||!exact(result,result_len,a->result,a->result_len))
        return fail(e,501U,VR_ERROR_UNAVAILABLE,"external complete authority held");
    a->used=true;*outcome=VR_V2_EXT_COMPLETE_PREWRITE;
    if(ticket_len>=13U&&!memcmp(ticket,"native-batch:",13U))
        return fail(e,409U,VR_ERROR_CONFLICT,"native batch settles only from original target receipts");
    if(!ticket_len||ticket_len>1024U)return fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"external ticket required");
    if(memchr(ticket,0,ticket_len))goto held;
    /* DTO already decoded by trusted owner; typed unsupported holds only at
     * the point where the original callback needs result comparison/write. */
    if(!begin(db,&tx,a,id,cancel,e))goto held;
    if(!vr_db_transaction_query(tx,"SELECT workflow_id::text,task_id::text,stage,generation::text,operation_key FROM vr2_jobs WHERE id=$1::uuid",
        1,(const char *const[]){id},&r,e))goto done;
    if(rows(r,0,5)){status=fail(e,404U,VR_ERROR_NOT_FOUND,"job not found");goto done;}
    if(!rows(r,1,5)||!uuid(vr_db_result_value(r,0,0,NULL),flow)||!uuid(vr_db_result_value(r,0,1,NULL),task)||
        !(v=vr_db_result_value(r,0,2,NULL))||!vr_db_result_value(r,0,3,NULL)||!vr_db_result_value(r,0,4,NULL))goto done;
    if(!known_stage(v)){status=fail(e,400U,VR_ERROR_INVALID_ARGUMENT,"bad stage");goto done;}
    memcpy(stage,v,strlen(v)+1U);
    v=vr_db_result_value(r,0,3,NULL);
    if(!v||strlen(v)>=sizeof(generation))goto done;
    memcpy(generation,v,strlen(v)+1U);vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT upper(status::text) FROM tasks WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){task},&r,e)||
        !rows(r,1,1)||!(v=vr_db_result_value(r,0,0,NULL)))goto done;
    bool canceled=!strcmp(v,"CANCELED");vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state FROM vr2_workflows WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){flow},&r,e)||
        !rows(r,1,1)||!(v=vr_db_result_value(r,0,0,NULL)))goto done;
    bool running=!strcmp(v,"running");vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT state,external_ticket,CASE WHEN octet_length(result::text)<=1048576 THEN result::text END,result IS NULL FROM vr2_jobs WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){id},&r,e)||!rows(r,1,4))goto done;
    v=vr_db_result_value(r,0,1,&n);
    if(!exact(v,n,ticket,ticket_len)){status=fail(e,409U,VR_ERROR_CONFLICT,"external ticket mismatch");goto done;}
    v=vr_db_result_value(r,0,0,NULL);if(!v)goto done;
    if(!strcmp(v,"succeeded")){
        /* SQL NULL is None, JSON null is Some(Value::Null). Replay comes
         * before task canceled/flow state checks, for every valid stage. */
        const char *null_flag=vr_db_result_value(r,0,3,NULL);
        if(!null_flag)goto done;
        if(!strcmp(null_flag,"t")){status=fail(e,409U,VR_ERROR_CONFLICT,"different result was previously committed");goto done;}
        if(strcmp(null_flag,"f"))goto done;
        v=vr_db_result_value(r,0,2,&n);
        if(!(stored=typed_doc(v,n))||!(incoming=typed_doc(result,result_len)))goto held;
        if(!value_equal(yyjson_doc_get_root(stored),yyjson_doc_get_root(incoming))){
            status=fail(e,409U,VR_ERROR_CONFLICT,"different result was previously committed");goto done;
        }
        replay=true;vr_db_result_free(r);r=NULL;
        if(!identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
        *outcome=VR_V2_EXT_COMPLETE_REPLAY_ACK_UNKNOWN;
        if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto held;}tx=NULL;
        a->commit_acknowledged=true;*outcome=VR_V2_EXT_COMPLETE_ACK_RETAINED;
        goto acknowledged;
    }
    if(strcmp(v,"awaiting")||!running||canceled){status=fail(e,409U,VR_ERROR_CONFLICT,"workflow not awaiting this external operation");goto done;}
    vr_db_result_free(r);r=NULL;
    /* Cleanup, manual-only Download, source recovery, or ordinary
     * non-Echo Download. SQL NULL proof absence differs from JSON null;
     * present invalid proof cannot fall through to another branch. */
    bool download=!strcmp(stage,"download");
    subtitle=!strcmp(stage,"subtitle");render=!strcmp(stage,"render");
    if(!download&&!subtitle&&!render&&strcmp(stage,"cleanup"))goto held;
    if(!(incoming=typed_doc(result,result_len))||!auth(db,a,id,cancel)||!identity(tx,a,e))goto held;
    if(download){
        if(!vr_db_transaction_query(tx,"SELECT configuration->'source_recovery' IS NULL,"
            " CASE WHEN octet_length((configuration->'source_recovery')::text)<=1048576"
            " THEN (configuration->'source_recovery')::text END,"
            " COALESCE(configuration->'manual_download_only'='true'::jsonb,false)"
            " FROM vr2_workflows WHERE id=$1::uuid",1,(const char *const[]){flow},&r,e)||!rows(r,1,3))goto held;
        v=vr_db_result_value(r,0,0,NULL);if(!v)goto held;
        if(!strcmp(v,"t")){
            v=vr_db_result_value(r,0,2,NULL);if(!v||(strcmp(v,"t")&&strcmp(v,"f")))goto held;
            ordinary=!strcmp(v,"f");
            if(ordinary&&!ordinary_non_echo(a))goto held;
        }else if(!strcmp(v,"f")){
            recovery=true;
            v=vr_db_result_value(r,0,1,&n);proof=typed_doc(v,n);
            if(!proof||!(a->recovery_proof=copy(v,n)))goto held;
        }else goto held;
        vr_db_result_free(r);r=NULL;
        if(recovery){
            recovery_state state=recovery_qualify(tx,a,task,proof,incoming,e);
            if(state==RECOVERY_MISMATCH){
                status=fail(e,409U,VR_ERROR_CONFLICT,"source recovery receipt differs from original asset");goto done;
            }
            if(state!=RECOVERY_MATCH)goto held;
        }
    }
    a->retained_result=canonical(incoming,&encoded_len);a->retained_ticket=copy(ticket,ticket_len);
    if(!a->retained_ticket||!a->retained_result||!encoded_len)goto held;
    /* Cleanup, ordinary Download and Subtitle load typed configuration.
     * Only structurally impossible dynamic Subtitle scheduling proceeds. */
    advance=ordinary||subtitle||render;
    if(!vr_db_transaction_query(tx,"SELECT CASE WHEN octet_length(w.request_json::text)<=1048576 THEN w.request_json::text END,"
        " CASE WHEN octet_length(" JOB_PRE "::text)<=4194304 THEN " JOB_PRE "::text END,"
        " CASE WHEN octet_length(to_jsonb(w)::text)<=4194304 THEN"
        " (CASE WHEN $6::boolean THEN " FLOW_ADVANCE " ELSE " FLOW_PRE " END)::text END,"
        " CASE WHEN octet_length(to_jsonb(t)::text)<=4194304 THEN"
        " (CASE WHEN $5::boolean THEN " TASK_PRE " ELSE to_jsonb(t) END)::text END,"
        " gen_random_uuid()::text,gen_random_uuid()::text FROM operation_inbox j JOIN pipeline_runs w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id WHERE j.id=$1::uuid AND w.id=$2::uuid AND t.id=$3::uuid"
        " AND j.runtime_engine='rust-v2' AND w.engine='rust-v2' AND w.task_id=t.id AND j.stage=$4::text",
        6,(const char *const[]){id,flow,task,stage,recovery?"true":"false",advance?"true":"false"},&r,e)||!rows(r,1,6))goto held;
    if(!download||ordinary){
        v=vr_db_result_value(r,0,0,&n);config=typed_doc(v,n);
        if(!config)goto held;
    }
    if(subtitle&&!subtitle_no_dynamic(a,config))goto held;
    if(!uuid(vr_db_result_value(r,0,4,NULL),job_event)||!uuid(vr_db_result_value(r,0,5,NULL),flow_event))goto held;
    a->job_before=snapshot(r,1);a->flow_before=snapshot(r,2);a->task_before=snapshot(r,3);
    if(!a->job_before||!a->flow_before||!a->task_before)goto held;
    vr_db_result_free(r);r=NULL;
    if(advance){
        if(render&&!render_qualify(tx,a,id,flow,task,ticket,ticket_len,incoming,config,e))goto held;
        if(!prepare_advance(tx,a,id,flow,task,generation,render?"dubbing":subtitle?"render":"subtitle",!render,e))goto held;
        if(subtitle&&!prepare_compat(tx,a,id,incoming,e))goto held;
    }else{
        if(!predicate(tx,"SELECT count(*)<=500 AND COALESCE(sum(octet_length(to_jsonb(o)::text)),0)<=4194304"
            " FROM operation_inbox o WHERE o.workflow_id=$2::uuid AND o.id<>$1::uuid",2,(const char *const[]){id,flow},e)||
            !vr_db_transaction_query(tx,SIBLINGS,2,(const char *const[]){id,flow},&r,e)||!rows(r,1,1)||
            !(a->siblings_before=snapshot(r,0)))goto held;
        vr_db_result_free(r);r=NULL;
    }
    if(!identity(tx,a,e)||!auth(db,a,id,cancel)||(ordinary&&!ordinary_non_echo(a))||
        (subtitle&&!subtitle_no_dynamic(a,config)))goto held;
    memcpy(a->task_id,task,37U);memcpy(a->flow_id,flow,37U);memcpy(a->job_event,job_event,37U);
    if(!advance)memcpy(a->flow_event,flow_event,37U);
    memcpy(a->attempted_stage,stage,strlen(stage)+1U);
    a->attempt_active=true;*outcome=VR_V2_EXT_COMPLETE_WRITE_ROLLBACK_UNCONFIRMED;
    if(subtitle&&(!mutate_compat(tx,a,id,e)||!identity(tx,a,e)||!auth(db,a,id,cancel)||!subtitle_no_dynamic(a,config)))goto held;
    if(!command(tx,"UPDATE vr2_jobs SET state='succeeded',result=$2::jsonb,last_error=NULL,lease_token=NULL,lease_until=NULL,finished_at=now(),updated_at=now() WHERE id=$1::uuid",
        2,(const char *const[]){id,a->retained_result},true,e)||!identity(tx,a,e)||!auth(db,a,id,cancel)||
        !command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES($3::uuid,$2::uuid,$1::uuid,'job.succeeded',jsonb_build_object('stage',$5::text,'result',$4::jsonb))",
        5,(const char *const[]){id,flow,job_event,a->retained_result,stage},true,e)||!identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
    if(advance){
        if(!settle_advance(tx,db,a,id,flow,task,cancel,!render,e))goto held;
        if(subtitle&&!verify_compat(tx,a,id,e))goto held;
        if(render&&!verify_render(tx,a,e))goto held;
    }else{
    if(!command(tx,"UPDATE vr2_workflows SET state='succeeded',updated_at=now() WHERE id=$1::uuid",1,(const char *const[]){flow},true,e)||
        !identity(tx,a,e)||!auth(db,a,id,cancel))goto held;
    if(recovery){
        /* Original SourceRecovery branch changes only this task after
         * successful job/event and workflow succeeded. */
        if(!command(tx,"UPDATE tasks SET status='downloaded'::task_status,error_code=NULL,error_message=NULL,updated_at=now() WHERE id=$1::uuid",
            1,(const char *const[]){task},true,e)||!identity(tx,a,e)||!auth(db,a,id,cancel)||
            !command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
            " VALUES($3::uuid,$2::uuid,$1::uuid,'workflow.source_recovered',jsonb_build_object('asset_id',$4::uuid))",
            4,(const char *const[]){id,flow,flow_event,a->recovery_asset},true,e)||
            !predicate(tx,"SELECT (" ASSETS ")::jsonb=$2::jsonb",
                2,(const char *const[]){task,a->assets_before},e))goto held;
    }else if(!command(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details) VALUES($3::uuid,$2::uuid,$1::uuid,'workflow.succeeded','{}'::jsonb)",
        3,(const char *const[]){id,flow,flow_event},true,e))goto held;
    }
    if(!predicate(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox j WHERE j.id=$1::uuid AND j.workflow_id=$2::uuid AND j.task_id=$3::uuid"
        " AND j.status='succeeded' AND j.last_error IS NULL AND j.lease_token IS NULL AND j.lease_until IS NULL"
        " AND j.finished_at=now() AND j.updated_at=now() AND " JOB_PRE "=$4::jsonb)"
        " AND EXISTS(SELECT 1 FROM pipeline_runs w WHERE w.id=$2::uuid AND w.task_id=$3::uuid"
        " AND w.updated_at=now() AND (($14::boolean AND w.state='running' AND w.current_stage=$15::text AND " FLOW_ADVANCE "=$5::jsonb)"
        " OR (NOT $14::boolean AND w.state='succeeded' AND " FLOW_PRE "=$5::jsonb)))"
        " AND EXISTS(SELECT 1 FROM tasks t WHERE t.id=$3::uuid AND"
        " (($12::boolean AND t.status='downloaded'::task_status AND t.error_code IS NULL AND t.error_message IS NULL"
        " AND t.updated_at=now() AND " TASK_PRE "=$6::jsonb) OR (NOT $12::boolean AND to_jsonb(t)=$6::jsonb)))"
        " AND EXISTS(SELECT 1 FROM workflow_events WHERE id=$7::uuid AND workflow_id=$2::uuid AND job_id=$1::uuid AND kind='job.succeeded'"
        " AND details=jsonb_build_object('stage',$11::text,'result',$9::jsonb))"
        " AND ($14::boolean OR EXISTS(SELECT 1 FROM workflow_events WHERE id=$8::uuid AND workflow_id=$2::uuid AND job_id=$1::uuid"
        " AND kind=CASE WHEN $12::boolean THEN 'workflow.source_recovered' ELSE 'workflow.succeeded' END"
        " AND details=CASE WHEN $12::boolean THEN jsonb_build_object('asset_id',$13::uuid) ELSE '{}'::jsonb END))"
        " AND ($14::boolean OR (" SIBLINGS ")::jsonb=$10::jsonb)",
        15,(const char *const[]){id,flow,task,a->job_before,a->flow_before,a->task_before,job_event,advance?NULL:flow_event,a->retained_result,a->siblings_before,stage,recovery?"true":"false",recovery?a->recovery_asset:NULL,advance?"true":"false",advance?a->next_stage:NULL},e))goto held;
    /* JSONB semantic comparison above is only structural ledger proof.
     * Prove both stored result and event result retain exact typed Value. */
    if(!vr_db_transaction_query(tx,"SELECT j.result::text,e.details->'result' FROM vr2_jobs j JOIN workflow_events e"
        " ON e.id=$2::uuid WHERE j.id=$1::uuid",2,(const char *const[]){id,job_event},&r,e)||!rows(r,1,2))goto held;
    for(size_t col=0;col<2U;++col){
        v=vr_db_result_value(r,0,col,&n);yyjson_doc_free(stored);stored=typed_doc(v,n);
        if(!stored||!value_equal(yyjson_doc_get_root(stored),yyjson_doc_get_root(incoming)))goto held;
    }
    vr_db_result_free(r);r=NULL;
    if(!identity(tx,a,e)||!auth(db,a,id,cancel)||(ordinary&&!ordinary_non_echo(a))||
        (subtitle&&!subtitle_no_dynamic(a,config)))goto held;
    *outcome=VR_V2_EXT_COMPLETE_COMMIT_UNKNOWN;
    if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto held;}tx=NULL;
    a->commit_acknowledged=true;*outcome=VR_V2_EXT_COMPLETE_ACK_RETAINED;
acknowledged:
    if(!auth(db,a,id,cancel)||(ordinary&&!ordinary_non_echo(a))||(subtitle&&!subtitle_no_dynamic(a,config)))goto held;
    {
        const char body[]="{\"status\":\"committed\"}";
        char *prepared=copy(body,sizeof(body)-1U);if(!prepared)goto held;
        *response=prepared;*response_len=sizeof(body)-1U;
    }
    *outcome=replay?VR_V2_EXT_COMPLETE_REPLAY:VR_V2_EXT_COMPLETE_COMMITTED;
    a->attempt_active=false;status=200U;vr_error_clear(e);goto done;
held:
    status=fail(e,503U,VR_ERROR_UNAVAILABLE,"external completion held; inspect retained outcome");
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(incoming);yyjson_doc_free(stored);yyjson_doc_free(config);yyjson_doc_free(proof);
    if(!a->attempt_active)release(a);
    return status;
}
