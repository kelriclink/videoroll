#define _GNU_SOURCE
#include "videoroll/v2_youtube_source_mutation_draft.h"
#include "videoroll/v2_youtube_sources_draft.h"
#include "videoroll/agent_verification.h"
#include "yyjson.h"
#include <unicode/utf8.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define BODY_MAX 65536U
#define FRAME_MAX (4U*1024U*1024U)
struct vr_v2_source_write_owner {
    vr_db_pool *db;pid_t pid,tid;dev_t mnt_dev,net_dev;ino_t mnt_ino,net_ino;
    char system_id[32],marker[128],decoded_id[64],authorized_pk[37],source_type[16],source_id[129];
    vr_v2_source_operation operation;const atomic_bool *cancel;
    bool authenticated,private_db,private_namespaces,exclusive_db,ingress_owned,body_present,consumed,tainted;
    bool attempted,commit_ack,rollback_unconfirmed,read_close_uncertain;
    size_t body_len;char body[BODY_MAX];
    char attempted_pk[37],before_hash[65],expected_hash[65];
};
static vr_v2_source_write_owner *registered=NULL;
static bool authority(const vr_v2_source_write_owner *a,vr_db_pool *db){
#if defined(VR_ENABLE_QUALIFIED_V2_SOURCE_MUTATION) && VR_ENABLE_QUALIFIED_V2_SOURCE_MUTATION == 1
    struct stat m,n;
    return a&&a==registered&&!a->tainted&&a->db==db&&a->pid==getpid()&&a->tid==(pid_t)syscall(SYS_gettid)&&
       a->authenticated&&a->private_db&&a->private_namespaces&&a->exclusive_db&&a->ingress_owned&&a->cancel&&
       memchr(a->system_id,0,sizeof(a->system_id))&&a->system_id[0]&&memchr(a->marker,0,sizeof(a->marker))&&a->marker[0]&&
       memchr(a->decoded_id,0,sizeof(a->decoded_id))&&memchr(a->authorized_pk,0,sizeof(a->authorized_pk))&&
       memchr(a->source_type,0,sizeof(a->source_type))&&memchr(a->source_id,0,sizeof(a->source_id))&&a->body_len<=BODY_MAX&&
       !stat("/proc/self/ns/mnt",&m)&&!stat("/proc/self/ns/net",&n)&&m.st_dev==a->mnt_dev&&m.st_ino==a->mnt_ino&&n.st_dev==a->net_dev&&n.st_ino==a->net_ino;
#else
    (void)a;(void)db;(void)registered;return false;
#endif
}
static bool alive(const atomic_bool *c){return c&&!atomic_load(c);}
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400||status==422?VR_ERROR_INVALID_ARGUMENT:status==404?VR_ERROR_NOT_FOUND:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);return status;
}
static bool exact_request(const vr_v2_source_write_owner *a,vr_v2_source_operation op,const char *id,const char *body,size_t n){
    if(op!=a->operation||n!=a->body_len||n>BODY_MAX||a->body_present!=(body!=NULL)||(!body&&n)||(n&&memcmp(body,a->body,n)))return false;
    if(op==VR_V2_SOURCE_CREATE)return !id&&!a->decoded_id[0]&&!a->authorized_pk[0]&&body&&n;
    if(op!=VR_V2_SOURCE_PATCH&&op!=VR_V2_SOURCE_DELETE)return false;
    if(!id||strnlen(id,sizeof(a->decoded_id))==sizeof(a->decoded_id)||strcmp(id,a->decoded_id))return false;
    return op==VR_V2_SOURCE_PATCH?body&&n:!body&&!n;
}
static bool uuid(const char *s,char out[37]){
    if(!s)return false;size_t n=strnlen(s,64U);if(n==64U||(n==45U&&memcmp(s,"urn:uuid:",9)))return false;
    unsigned char id[16];static const char hex[]="0123456789abcdef";
    if(!vr_agent_uuid_parse(s,n,id))return false;
    size_t at=0;for(size_t i=0;i<16U;i++){if(i==4U||i==6U||i==8U||i==10U)out[at++]='-';out[at++]=hex[id[i]>>4U];out[at++]=hex[id[i]&15U];}
    out[at]=0;return true;
}
typedef struct {
    const char *kind,*id,*supplied_url,*license,*display;
    size_t kind_n,id_n,url_n,license_n,display_n;
    bool enabled,auto_process,has_enabled,has_auto,has_interval,has_limit;
    int32_t interval,limit;char name[1021],derived[200];
    char interval_text[24],limit_text[24];
} fields;
static bool str_value(yyjson_val *v,const char **p,size_t *n,bool optional){
    if(yyjson_is_null(v)&&optional){*p=NULL;*n=0;return true;}
    if(!yyjson_is_str(v))return false;*p=yyjson_get_str(v);*n=yyjson_get_len(v);
    return *p&&!memchr(*p,0,*n);
}
static bool i32_value(yyjson_val *v,int32_t *out){
    if(yyjson_is_uint(v)){uint64_t k=yyjson_get_uint(v);if(k>INT32_MAX)return false;*out=(int32_t)k;return true;}
    if(yyjson_is_sint(v)){int64_t k=yyjson_get_sint(v);if(k<INT32_MIN||k>INT32_MAX)return false;*out=(int32_t)k;return true;}
    return false;
}
static int32_t clamp(int32_t n,int32_t max){return n<1?1:n>max?max:n;}
static bool truncate_display(fields *f){
    if(!f->display)return true;
    int32_t i=0;unsigned count=0;size_t bytes=0;
    while((size_t)i<f->display_n){UChar32 c;U8_NEXT((const uint8_t *)f->display,i,(int32_t)f->display_n,c);if(c<0)return false;if(count<255U){bytes=(size_t)i;++count;}}
    if(bytes>=sizeof(f->name))return false;memcpy(f->name,f->display,bytes);f->name[bytes]=0;f->display=f->name;return true;
}
enum {F_KIND,F_ID,F_URL,F_DISPLAY,F_LICENSE,F_ENABLED,F_INTERVAL,F_LIMIT,F_AUTO,F_COUNT};
static int field_id(yyjson_val *key,bool create){
    static const char *const keys[]={"source_type","source_id","source_url","display_name","license","enabled","scan_interval_minutes","scan_limit","auto_process"};
    const char *p=yyjson_get_str(key);size_t n=yyjson_get_len(key);
    for(int i=0;i<F_COUNT;i++)if((create||i==F_DISPLAY||i>=F_ENABLED)&&strlen(keys[i])==n&&!memcmp(p,keys[i],n))return i;
    return -1;
}
/* Conservative recursive extractor bound before decoding. JSON parser
 * separately verifies balanced delimiters and escapes. */
static bool depth_qualified(const char *raw,size_t n){
    unsigned depth=0;bool string=false,escape=false;
    for(size_t i=0;i<n;i++){unsigned char c=(unsigned char)raw[i];
        if(string){if(escape)escape=false;else if(c==92U)escape=true;else if(c=='"')string=false;}
        else if(c=='"')string=true;else if(c=='{'||c=='['){if(++depth>=128U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}}
    return true;
}
static int decode(yyjson_doc **doc,const char *body,size_t n,bool create,fields *f,vr_error *e){
    /* Full serde JSON syntax; only object form is qualified. Unknown fields
     * are ignored, including PATCH license/proof, as serde defaults do. */
    if(!depth_qualified(body,n))return fail(e,503,"source JSON depth outside qualified extractor");
    *doc=yyjson_read(body,n,0);if(!*doc)return fail(e,400,"invalid source JSON");
    yyjson_val *root=yyjson_doc_get_root(*doc);if(!yyjson_is_obj(root))return fail(e,503,"source JSON extractor shape not qualified");
    if(create){f->license="unknown";f->license_n=7;f->enabled=f->auto_process=true;f->interval=60;f->limit=20;f->has_enabled=f->has_auto=f->has_interval=f->has_limit=true;}
    unsigned seen=0;yyjson_obj_iter iter=yyjson_obj_iter_with(root);yyjson_val *key;
    while((key=yyjson_obj_iter_next(&iter))){
        int k=field_id(key,create);if(k<0)continue;unsigned bit=1U<<(unsigned)k;
        if(seen&bit)return fail(e,422,"duplicate source field");seen|=bit;yyjson_val *v=yyjson_obj_iter_get_val(key);
        if(yyjson_is_str(v)&&memchr(yyjson_get_str(v),0,yyjson_get_len(v)))return fail(e,503,"source string contains unqualified NUL");
        bool ok=true,optional=!create;
        switch(k){
        case F_KIND:ok=str_value(v,&f->kind,&f->kind_n,false);break;
        case F_ID:ok=str_value(v,&f->id,&f->id_n,false);break;
        case F_URL:ok=str_value(v,&f->supplied_url,&f->url_n,true);break;
        case F_DISPLAY:ok=str_value(v,&f->display,&f->display_n,true);break;
        case F_LICENSE:ok=str_value(v,&f->license,&f->license_n,false);break;
        case F_ENABLED:if(optional&&yyjson_is_null(v))break;ok=yyjson_is_bool(v);if(ok){f->has_enabled=true;f->enabled=yyjson_get_bool(v);}break;
        case F_AUTO:if(optional&&yyjson_is_null(v))break;ok=yyjson_is_bool(v);if(ok){f->has_auto=true;f->auto_process=yyjson_get_bool(v);}break;
        case F_INTERVAL:if(optional&&yyjson_is_null(v))break;if(yyjson_is_sint(v)&&yyjson_get_sint(v)==0)return fail(e,503,"signed zero source interval not qualified");ok=i32_value(v,&f->interval);if(ok)f->has_interval=true;break;
        case F_LIMIT:if(optional&&yyjson_is_null(v))break;if(yyjson_is_sint(v)&&yyjson_get_sint(v)==0)return fail(e,503,"signed zero source limit not qualified");ok=i32_value(v,&f->limit);if(ok)f->has_limit=true;break;
        default:ok=false;break;
        }
        if(!ok)return fail(e,422,"invalid typed source field");
    }
    if(create&&(!f->kind||!f->id))return fail(e,422,"missing YouTube source type or identifier");
    if(!truncate_display(f))return fail(e,503,"display name encoding not qualified");
    if(f->has_interval){f->interval=clamp(f->interval,1440);snprintf(f->interval_text,sizeof(f->interval_text),"%" PRId32,f->interval);}
    if(f->has_limit){f->limit=clamp(f->limit,200);snprintf(f->limit_text,sizeof(f->limit_text),"%" PRId32,f->limit);}
    return 200;
}
/* Only an indisputably valid literal ASCII HTTPS YouTube URL subset is
 * accepted; no DNS or provider, and the supplied value is never persisted.
 * Other WHATWG cases (ports, case/IDNA, escapes, credentials, malformed URL
 * errors) await exact reqwest URL parity and are held, not guessed. */
static bool url_qualified(const fields *f){
    if(!f->supplied_url)return true;
    if(f->url_n<9U||memcmp(f->supplied_url,"https://",8))return false;
    const char *p=f->supplied_url+8;size_t n=f->url_n-8,host=0;
    while(host<n&&p[host]!='/'&&p[host]!='?'&&p[host]!='#')++host;
    if(!((host==11U&&!memcmp(p,"youtube.com",11U))||(host==15U&&!memcmp(p,"www.youtube.com",15U))||(host==13U&&!memcmp(p,"m.youtube.com",13U))))return false;
    for(size_t i=host;i<n;i++){unsigned char c=(unsigned char)p[i];if(c<33U||c>126U||c=='%'||c==92U)return false;}
    return true;
}
static int create_fields(fields *f,const vr_v2_source_write_owner *o,vr_error *e){
    if(strcmp(f->kind,"channel")&&strcmp(f->kind,"playlist"))return fail(e,400,"YouTube source type must be channel or playlist");
    if(f->id_n<8U||f->id_n>128U)return fail(e,400,"YouTube source ID malformed");
    for(size_t i=0;i<f->id_n;i++){unsigned char c=(unsigned char)f->id[i];if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return fail(e,400,"YouTube source ID malformed");}
    if(!url_qualified(f))return fail(e,503,"YouTube source URL outside qualified parser subset");
    if(strcmp(f->license,"own")&&strcmp(f->license,"authorized")&&strcmp(f->license,"cc")&&strcmp(f->license,"unknown"))return fail(e,400,"invalid source license");
    if(strcmp(f->kind,o->source_type)||strcmp(f->id,o->source_id))return fail(e,503,"YouTube source create identity not owned");
    int n=snprintf(f->derived,sizeof(f->derived),!strcmp(f->kind,"channel")?"https://www.youtube.com/channel/%s/videos":"https://www.youtube.com/playlist?list=%s",f->id);
    return n>0&&(size_t)n<sizeof(f->derived)?200:fail(e,503,"YouTube source canonical URL outside bounds");
}
static bool command(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_type(r)==VR_DB_RESULT_COMMAND;vr_db_result_free(r);return ok;
}
static bool truth(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e);const char *v=ok&&vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    ok=v&&!strcmp(v,"t");vr_db_result_free(r);return ok;
}
static bool identity(vr_db_transaction *tx,const vr_v2_source_write_owner *a,vr_error *e){
    return truth(tx,"SELECT current_database()='postgres' AND current_user='postgres' AND inet_server_addr() IS NULL"
       " AND (SELECT system_identifier::text FROM pg_control_system())=$1"
       " AND EXISTS(SELECT 1 FROM app_settings WHERE key='b235.synthetic.youtube.mutation' AND value_json=to_jsonb($2::text))"
       " AND NOT EXISTS(SELECT 1 FROM pg_stat_activity WHERE datid=(SELECT oid FROM pg_database WHERE datname=current_database())"
       " AND backend_type='client backend' AND pid<>pg_backend_pid())",2,(const char *const[]){a->system_id,a->marker},e);
}
static bool begin(vr_db_pool *db,const vr_v2_source_write_owner *a,vr_db_transaction **tx,bool read,vr_error *e){
    return authority(a,db)&&vr_db_transaction_begin(db,tx,e)&&command(*tx,read?"SET TRANSACTION READ ONLY":"SET TRANSACTION READ WRITE",0,NULL,e)&&
       command(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,e)&&command(*tx,"SET LOCAL lock_timeout='1s'",0,NULL,e)&&
       command(*tx,"SET LOCAL TIME ZONE 'UTC'",0,NULL,e)&&command(*tx,"SET LOCAL search_path=public,pg_catalog",0,NULL,e)&&identity(*tx,a,e);
}
static bool current(vr_db_transaction *tx,const vr_v2_source_write_owner *a,const atomic_bool *c,vr_error *e){return authority(a,a->db)&&c==a->cancel&&alive(c)&&identity(tx,a,e)&&authority(a,a->db)&&c==a->cancel&&alive(c);}
static bool finish(vr_db_transaction **tx,vr_v2_source_write_owner *a,vr_error *e){
    if(!*tx)return true;vr_db_transaction *t=*tx;*tx=NULL;vr_error old={0};if(e)old=*e;
    if(vr_db_transaction_commit(t,e)){if(e)*e=old;return true;}
    a->tainted=true;if(a->commit_ack)a->read_close_uncertain=true;return false;
}
static bool copy(const vr_db_result *r,size_t c,char *out,size_t cap){
    size_t n=0;const char *v=vr_db_result_rows(r)==1?vr_db_result_value(r,0,c,&n):NULL;
    if(!v||!n||n>=cap||memchr(v,0,n))return false;memcpy(out,v,n);out[n]=0;return true;
}
#define HASH(expr) "encode(sha256(convert_to((" expr ")::text,'UTF8')),'hex')"
#define ROW_HASH HASH("to_jsonb(s)")
static const char create_sql[]="INSERT INTO youtube_sources(id,source_type,source_id,source_url,display_name,license,enabled,scan_interval_minutes,scan_limit,auto_process,last_scan_discovered_count,last_scan_created_count,last_scan_started_pipeline_count,last_scan_skipped_duplicates) VALUES($1::uuid,$2::youtube_source_type,$3,$4,$5,$6::youtube_source_license,$7::boolean,$8::integer,$9::integer,$10::boolean,0,0,0,0)";
static const char create_proof[]="SELECT " ROW_HASH " FROM youtube_sources s WHERE id=$1::uuid AND source_type=$2::youtube_source_type AND source_id=$3 AND source_url=$4 AND display_name IS NOT DISTINCT FROM $5::text AND license=$6::youtube_source_license AND enabled=$7::boolean AND scan_interval_minutes=$8::integer AND scan_limit=$9::integer AND auto_process=$10::boolean AND proof_url IS NULL AND last_scan_discovered_count=0 AND last_scan_created_count=0 AND last_scan_started_pipeline_count=0 AND last_scan_skipped_duplicates=0 AND created_at=now() AND updated_at=now()";
static const char patch_sql[]="UPDATE youtube_sources SET enabled=COALESCE($1::boolean,enabled),auto_process=COALESCE($2::boolean,auto_process),scan_interval_minutes=COALESCE($3::integer,scan_interval_minutes),scan_limit=COALESCE($4::integer,scan_limit),display_name=COALESCE($5::text,display_name),updated_at=now() WHERE id=$6::uuid";
static const char patch_proof[]="SELECT " ROW_HASH "," HASH("to_jsonb(s)||jsonb_build_object('enabled',COALESCE($1::boolean,enabled),'auto_process',COALESCE($2::boolean,auto_process),'scan_interval_minutes',COALESCE($3::integer,scan_interval_minutes),'scan_limit',COALESCE($4::integer,scan_limit),'display_name',COALESCE($5::text,display_name),'updated_at',now())") " FROM youtube_sources s WHERE id=$6::uuid FOR UPDATE";
static bool affected(vr_db_transaction *tx,const char *sql,int n,const char *const *p,vr_error *e){
    vr_db_result *r=NULL;unsigned long count=0;bool ok=vr_db_transaction_query(tx,sql,n,p,&r,e)&&vr_db_result_affected_rows(r,&count)&&count==1U;vr_db_result_free(r);return ok;
}
static bool proof(vr_db_transaction *tx,const vr_v2_source_write_owner *o,vr_error *e){
    if(o->operation==VR_V2_SOURCE_DELETE)return truth(tx,"SELECT NOT EXISTS(SELECT 1 FROM youtube_sources WHERE id=$1::uuid)",1,(const char *const[]){o->attempted_pk},e);
    return truth(tx,"SELECT EXISTS(SELECT 1 FROM youtube_sources s WHERE id=$1::uuid AND " ROW_HASH "=$2)",2,(const char *const[]){o->attempted_pk,o->expected_hash},e);
}
int vr_v2_youtube_source_mutation_draft(vr_db_pool *db,const vr_v2_source_write_owner *a,
    vr_v2_source_operation op,const char *id,const char *body,size_t body_len,const atomic_bool *cancel,
    vr_v2_source_outcome *out,char **response,size_t *length,vr_error *e){
    if(!out||*out!=VR_V2_SOURCE_NOT_ACKED||!response||*response||!length||*length||!alive(cancel)||!authority(a,db)||a->consumed||cancel!=a->cancel||
       !exact_request(a,op,id,body,body_len))return fail(e,503,"YouTube source mutation owner not qualified");
    vr_v2_source_write_owner *o=registered;o->consumed=true;
    yyjson_doc *doc=NULL;fields f={0};int status=503;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;char *prepared=NULL;size_t len=0;
    if(op!=VR_V2_SOURCE_DELETE){
        status=decode(&doc,a->body,a->body_len,op==VR_V2_SOURCE_CREATE,&f,e);
        if(status!=200){yyjson_doc_free(doc);return status;}
    }
    if(op==VR_V2_SOURCE_CREATE){
        status=create_fields(&f,a,e);if(status!=200){yyjson_doc_free(doc);return status;}
    }else{
        if(!uuid(a->decoded_id,o->attempted_pk)){yyjson_doc_free(doc);return fail(e,400,"invalid YouTube source identifier");}
        if(strcmp(a->authorized_pk,o->attempted_pk)){yyjson_doc_free(doc);return fail(e,503,"YouTube source mutation identifier not owned");}
    }
    status=503;
    if(!alive(cancel)||!authority(a,db)||cancel!=a->cancel||!begin(db,a,&tx,false,e)||!truth(tx,"SELECT EXISTS(SELECT 1 FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='public' AND c.relname='youtube_sources' AND c.relkind='r')"
       " AND NOT EXISTS(SELECT 1 FROM pg_constraint WHERE contype='f' AND confrelid='public.youtube_sources'::regclass)",0,NULL,e)||!current(tx,o,cancel,e))goto done;
    if(op==VR_V2_SOURCE_CREATE){
        if(!vr_db_transaction_query(tx,"SELECT gen_random_uuid()::text,EXISTS(SELECT 1 FROM youtube_sources WHERE source_type=$1::youtube_source_type AND source_id=$2)",2,(const char *const[]){f.kind,f.id},&r,e)||!copy(r,0,o->attempted_pk,sizeof(o->attempted_pk)))goto done;
        const char *exists=vr_db_result_value(r,0,1,NULL);if(!exists)goto done;
        if(!strcmp(exists,"t")){status=fail(e,500,"internal server error");goto no_write;}
        if(strcmp(exists,"f")||!current(tx,o,cancel,e))goto done;
        vr_db_result_free(r);r=NULL;
        const char *p[]={o->attempted_pk,f.kind,f.id,f.derived,f.display,f.license,f.enabled?"true":"false",f.interval_text,f.limit_text,f.auto_process?"true":"false"};
        o->attempted=true;
        if(!affected(tx,create_sql,10,p,e)||!vr_db_transaction_query(tx,create_proof,10,p,&r,e)||!copy(r,0,o->expected_hash,sizeof(o->expected_hash)))goto done;
    }else if(op==VR_V2_SOURCE_PATCH){
        const char *p[]={f.has_enabled?(f.enabled?"true":"false"):NULL,f.has_auto?(f.auto_process?"true":"false"):NULL,f.has_interval?f.interval_text:NULL,f.has_limit?f.limit_text:NULL,f.display,o->attempted_pk};
        if(!vr_db_transaction_query(tx,patch_proof,6,p,&r,e))goto done;
        if(!vr_db_result_rows(r)){status=fail(e,404,"YouTube source not found");goto no_write;}
        if(!copy(r,0,o->before_hash,sizeof(o->before_hash))||!copy(r,1,o->expected_hash,sizeof(o->expected_hash))||!current(tx,o,cancel,e))goto done;
        vr_db_result_free(r);r=NULL;o->attempted=true;
        if(!affected(tx,patch_sql,6,p,e))goto done;
    }else{
        if(!vr_db_transaction_query(tx,"SELECT " ROW_HASH " FROM youtube_sources s WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){o->attempted_pk},&r,e))goto done;
        if(!vr_db_result_rows(r)){status=fail(e,404,"YouTube source not found");goto no_write;}
        if(!copy(r,0,o->before_hash,sizeof(o->before_hash))||!current(tx,o,cancel,e))goto done;
        vr_db_result_free(r);r=NULL;o->attempted=true;
        if(!affected(tx,"DELETE FROM youtube_sources WHERE id=$1::uuid",1,(const char *const[]){o->attempted_pk},e))goto done;
    }
    vr_db_result_free(r);r=NULL;
    if(!proof(tx,o,e)||!current(tx,o,cancel,e)||!finish(&tx,o,e))goto done;
    o->commit_ack=true;*out=VR_V2_SOURCE_COMMITTED_HELD;
    if(!alive(cancel)||!authority(o,db)||cancel!=o->cancel||!begin(db,o,&tx,true,e)||!proof(tx,o,e)||!current(tx,o,cancel,e))goto done;
    if(op!=VR_V2_SOURCE_DELETE){
        if(!vr_db_transaction_query(tx,vr_v2_youtube_source_detail_projection_sql(),1,(const char *const[]){o->attempted_pk},&r,e)||vr_db_result_rows(r)!=1U||vr_db_result_columns(r)!=3U)goto done;
        const char *count=vr_db_result_value(r,0,0,NULL),*typed=vr_db_result_value(r,0,1,NULL),*value=vr_db_result_value(r,0,2,&len);
        if(!count||strcmp(count,"1")||!typed||strcmp(typed,"t")||!value||!len||len>FRAME_MAX||memchr(value,0,len))goto done;
        prepared=malloc(len+1U);if(!prepared)goto done;memcpy(prepared,value,len);prepared[len]=0;
    }
    vr_db_result_free(r);r=NULL;
    if(!current(tx,o,cancel,e)||!finish(&tx,o,e)||!authority(a,db)||cancel!=a->cancel||!alive(cancel))goto done;
    yyjson_doc_free(doc);*response=prepared;*length=len;*out=VR_V2_SOURCE_COMMITTED;
    return op==VR_V2_SOURCE_CREATE?201:op==VR_V2_SOURCE_PATCH?200:204;
no_write:
    vr_db_result_free(r);r=NULL;
    if(current(tx,o,cancel,e)&&finish(&tx,o,e)&&authority(a,db)&&cancel==a->cancel&&alive(cancel)){yyjson_doc_free(doc);return status;}
done:
    vr_db_result_free(r);free(prepared);yyjson_doc_free(doc);
    if(o->attempted&&!o->commit_ack){o->tainted=true;o->rollback_unconfirmed=tx!=NULL;*out=VR_V2_SOURCE_WRITE_UNKNOWN;}
    if(o->commit_ack){o->tainted=true;if(tx)o->read_close_uncertain=true;}
    if(tx){o->tainted=true;vr_db_transaction_rollback(tx);}
    return fail(e,503,"YouTube source mutation outcome or owner not qualified; no retry");
}
