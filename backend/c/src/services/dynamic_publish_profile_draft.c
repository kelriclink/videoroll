#define _POSIX_C_SOURCE 200809L
#include "videoroll/dynamic_publish_profile_draft.h"
#include "videoroll/publish_media_locked_bridge_draft.h"
#include "videoroll/management.h"
#include "videoroll/publish_meta.h"
#include "videoroll/sau_direct_admission.h"
#include "videoroll/storage.h"
#include "subtitle_request.h"
#include <yyjson.h>
#include <unicode/utf8.h>
#include <unicode/uchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MAX (2U*1024U*1024U)
#define KEY_MAX 1024U
static const char *const names[]={"bilibili","douyin","xiaohongshu","kuaishou"};
static int fail(vr_error *e,int s,const char *m){
    vr_error_set(e,s==400?VR_ERROR_INVALID_ARGUMENT:s==404?VR_ERROR_NOT_FOUND:s==409?VR_ERROR_CONFLICT:s==501||s==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",m);return s;
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static const char *str(yyjson_val *v){return yyjson_is_str(v)&&strlen(yyjson_get_str(v))==yyjson_get_len(v)?yyjson_get_str(v):NULL;}
static yyjson_doc *read_doc(const char *p){return p&&strlen(p)<=MAX?yyjson_read(p,strlen(p),0):NULL;}
static const char *getstr(yyjson_val *v,const char *k,const char *fallback){const char *s=str(yyjson_obj_get(v,k));return s?s:fallback;}
static int selection(yyjson_val *p,yyjson_val *o,vr_auto_publish_selection *r,vr_error *e){
    memset(r,0,sizeof(*r));yyjson_val *b=yyjson_obj_get(o,"auto_publish");
    if(!yyjson_is_bool(b))b=yyjson_obj_get(p,"auto_publish");
    r->enabled=yyjson_is_bool(b)?yyjson_get_bool(b):true;
    yyjson_val *a=yyjson_obj_get(o,"auto_publish_platforms");
    if(!a)a=yyjson_obj_get(p,"auto_publish_platforms");
    if(!a)return 200;
    if(!yyjson_is_arr(a))return fail(e,400,"invalid input: auto_publish_platforms must be an array");
    if(yyjson_arr_size(a)>4)return fail(e,400,"invalid input: too many auto publish platform targets");
    size_t i,n;yyjson_val *v;yyjson_arr_foreach(a,i,n,v){
        const char *s=str(v);if(!s)return fail(e,400,"invalid input: invalid auto publish platform");
        size_t j=0;for(;j<4;j++)if(!strcmp(s,names[j]))break;
        if(j==4)return fail(e,400,"invalid input: unknown auto publish platform");
        bool dupe=false;for(size_t k=0;k<r->count;k++)if(r->targets[k]==names[j])dupe=true;
        if(!dupe)r->targets[r->count++]=names[j];
    }return 200;
}
int vr_auto_publish_select_draft(const char *p,const char *o,vr_auto_publish_selection *s,vr_error *e){
    if(!s)return fail(e,500,"internal server error");
    memset(s,0,sizeof(*s));yyjson_doc *a=read_doc(p),*b=read_doc(o);
    int rc=a&&b?selection(yyjson_doc_get_root(a),yyjson_doc_get_root(b),s,e):fail(e,400,"invalid input: automatic publication configuration");
    yyjson_doc_free(a);yyjson_doc_free(b);return rc;
}
vr_auto_publish_branch vr_auto_publish_branch_draft(const vr_auto_publish_selection *s,bool mixed,bool direct){
    if(!s||!s->enabled||!s->count)return VR_AUTO_SKIP;
    for(size_t i=0;i<s->count;i++)if(strcmp(s->targets[i],"bilibili")&&mixed)return VR_AUTO_MIXED;
    return direct?VR_AUTO_DIRECT_BILI:VR_AUTO_REMOTE;
}
static bool uuid(const char *s){char canon[37];return s&&strlen(s)==36&&vr_subtitle_uuid(s,36,canon)&&!strcmp(canon,s);}
static bool key_valid(const char *s){return s&&strlen(s)<=KEY_MAX&&vr_storage_key_valid(s,strlen(s));}
void vr_auto_profile_prepared_clear(vr_auto_profile_prepared *o){
    if(o){free(o->body);free(o->snapshot);free(o->p2_key);memset(o,0,sizeof(*o));}
}
/* Read only selected policy fields (never raw settings or credentials).
 * jsonb_strip_nulls would erase explicit null overrides: preserve keys
 * using jsonb_each filtered by name, with pre-projection length/depth. */
#define BOUNDED(v) "octet_length((" v ")::text)<=2097152 AND NOT jsonb_path_exists((" v "),'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') AND NOT jsonb_path_exists((" v "),'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))')"
/* Preserve absent keys and relevant wrong-type distinctions without
 * transferring arbitrary nested settings or credentials. Oversized known
 * scalars are deliberately rejected via the source qualification guard. */
#define POLICY_VALUE "CASE WHEN key='auto_publish_platforms' THEN CASE WHEN jsonb_typeof(value)<>'array' THEN 'null'::jsonb WHEN jsonb_array_length(value)>4 THEN '[null,null,null,null,null]'::jsonb ELSE (SELECT COALESCE(jsonb_agg(CASE WHEN jsonb_typeof(item)='string' AND octet_length(item#>>'{}')<=32 THEN item WHEN jsonb_typeof(item)='string' THEN to_jsonb(''::text) ELSE 'null'::jsonb END ORDER BY idx),'[]'::jsonb) FROM jsonb_array_elements(value) WITH ORDINALITY AS a(item,idx)) END WHEN key='auto_publish_dubbing_job_id' THEN CASE WHEN value='null'::jsonb THEN value WHEN jsonb_typeof(value)='string' AND octet_length(value#>>'{}')<=128 THEN value ELSE 'false'::jsonb END WHEN jsonb_typeof(value) IN ('boolean','null') THEN value WHEN jsonb_typeof(value)='string' AND octet_length(value#>>'{}')<=4096 THEN value ELSE 'null'::jsonb END"
#define PROJECT(v,keys) "(SELECT COALESCE(jsonb_object_agg(key," POLICY_VALUE "),'{}'::jsonb) FROM jsonb_each(CASE WHEN jsonb_typeof(" v ")='object' THEN " v " ELSE '{}'::jsonb END) WHERE key IN (" keys "))"
static const char SNAPSHOT[]=
    "WITH source AS (SELECT w.id,w.configuration c,t.source_license::text<>'unknown' AND t.runtime_owner='rust' AND t.status::text<>'canceled' AND t.stopped_status IS NULL auth,t.source_type::text='youtube' external,"
    " COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb) p"
    " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id AND t.id=w.task_id"
    " WHERE j.id=$1::uuid AND w.id=$2::uuid AND t.id=$3::uuid AND j.lease_token=$4::uuid"
    " AND j.generation=$5::integer AND w.generation=$5::integer AND w.current_stage='publish' AND w.state='running' AND j.stage='publish' AND j.state='running'"
    " AND isfinite(j.lease_until) AND j.lease_until>clock_timestamp() AND j.lease_until>now()),"
    " qualified AS (SELECT * FROM source WHERE " BOUNDED("c") " AND " BOUNDED("p") " AND NOT (c?'after_render_publish')"
    " AND NOT EXISTS(SELECT 1 FROM jsonb_each(CASE WHEN jsonb_typeof(p)='object' THEN p ELSE '{}'::jsonb END) WHERE key IN ('publish_title_prefix','publish_typeid_mode','auto_dub_p2_prefix') AND jsonb_typeof(value)='string' AND octet_length(value#>>'{}')>4096)),"
    " fields AS (SELECT auth,external,encode(sha256(convert_to(c::text,'UTF8')),'hex') config_digest,encode(sha256(convert_to(p::text,'UTF8')),'hex') profile_digest," PROJECT("c","'auto_publish','auto_publish_platforms','auto_publish_dubbing_job_id'") " c,"
    PROJECT("p","'auto_publish','auto_publish_platforms','publish_title_prefix','publish_use_youtube_cover','publish_typeid_mode','auto_dub_p2','auto_dub_p2_prefix'") " p FROM qualified)"
    " SELECT CASE WHEN octet_length(out::text)<=2097152 THEN out::text END FROM ("
    " SELECT jsonb_build_object('authorized',auth,'external',external,'config_digest',config_digest,'profile_digest',profile_digest,'profile',p,'overrides',c,"
    " 'subtitle_id',(SELECT id::text FROM vr2_jobs WHERE workflow_id=$2::uuid AND stage='subtitle' AND state='succeeded' ORDER BY created_at DESC LIMIT 1),"
    " 'subtitle_digest',(SELECT CASE WHEN octet_length(result::text)<=2097152 THEN encode(sha256(convert_to(result::text,'UTF8')),'hex') END FROM vr2_jobs WHERE workflow_id=$2::uuid AND stage='subtitle' AND state='succeeded' ORDER BY created_at DESC LIMIT 1),"
    " 'no_speech',COALESCE((SELECT result->>'no_speech'='true' FROM vr2_jobs WHERE workflow_id=$2::uuid AND stage='subtitle' AND state='succeeded' ORDER BY created_at DESC LIMIT 1),false),"
    " 'meta_key',(SELECT a.storage_key FROM assets a WHERE a.task_id=$3::uuid AND a.kind::text='metadata_json' ORDER BY created_at DESC,id DESC LIMIT 1),"
    " 'video',(SELECT a.storage_key FROM assets a WHERE a.task_id=$3::uuid AND a.kind::text='video_final' AND (a.storage_key NOT LIKE 'v2/%' OR EXISTS(SELECT 1 FROM storage_objects o WHERE o.storage_key=a.storage_key AND o.state='live')) ORDER BY created_at DESC,id DESC LIMIT 1),"
    " 'cover',(SELECT a.storage_key FROM assets a WHERE a.task_id=$3::uuid AND a.kind::text='cover_image' ORDER BY created_at DESC,id DESC LIMIT 1),"
    " 'accounts',CASE WHEN auth THEN (SELECT COALESCE(jsonb_object_agg(n,(SELECT id::text FROM accounts WHERE platform::text=n AND is_active AND check_state='valid' ORDER BY created_at DESC,id DESC LIMIT 1)),'{}'::jsonb) FROM unnest(ARRAY['douyin','xiaohongshu','kuaishou']) AS targets(n)) ELSE '{}'::jsonb END) out FROM fields) q";
static int snapshot(vr_db_pool *db,vr_db_transaction *tx,const vr_publish_auto_parent *p,char **out,vr_error *e){
    *out=NULL;if(!p||!uuid(p->job_id)||!uuid(p->workflow_id)||!uuid(p->task_id)||!uuid(p->lease_token)||!p->stage||strcmp(p->stage,"publish"))return fail(e,501,"automatic publication parent proof not qualified");
    char gen[32];snprintf(gen,sizeof(gen),"%d",p->generation);const char *params[]={p->job_id,p->workflow_id,p->task_id,p->lease_token,gen};
    vr_db_result *r=NULL;int status=500;
    if(!(tx?vr_db_transaction_query(tx,SNAPSHOT,5,params,&r,e):vr_db_query_params(db,SNAPSHOT,5,params,&r,e)))goto done;
    if(vr_db_result_rows(r)!=1){status=fail(e,409,"conflict: automatic publish stage lease or dynamic configuration lost");goto done;}
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);
    if(!v||n==0||n>MAX||memchr(v,0,n)){status=fail(e,501,"automatic publication policy exceeds bounds");goto done;}
    *out=strndup(v,n);if(*out)status=200;
done:vr_db_result_free(r);return status;
}
typedef struct{char job[37],digest[65];} p2_identity;
static bool hashstr(const char *s){if(!s||strlen(s)!=64)return false;for(size_t i=0;i<64;i++)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;return true;}
#define P2_SQL "SELECT dubbing_output_video_key,id::text,encode(sha256(convert_to(jsonb_build_array(workflow_id,generation,dubbing_source_video_key,dubbing_source_srt_key,dubbing_output_video_key,dubbing_model_job_id,dubbing_model_status,dubbing_run_created_at)::text,'UTF8')),'hex') FROM operation_inbox WHERE (($3::uuid IS NULL AND workflow_id=$1::uuid) OR id=$3::uuid) AND task_id=$2::uuid AND runtime_engine='rust-v2' AND stage='dubbing' AND status='succeeded' AND dubbing_model_status='succeeded' ORDER BY created_at DESC,id DESC LIMIT 1"
static int p2(vr_db_pool *db,vr_db_transaction *tx,const vr_publish_auto_parent *p,const char *selected,char **out,p2_identity *identity,vr_error *e){
    *out=NULL;memset(identity,0,sizeof(*identity));const char *args[]={p->workflow_id,p->task_id,selected};vr_db_result *r=NULL;int status=500;
    if(!(tx?vr_db_transaction_query(tx,P2_SQL " FOR UPDATE",3,args,&r,e):vr_db_query_params(db,P2_SQL,3,args,&r,e)))goto done;
    size_t n=0;const char *v=vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,&n):NULL;
    if(!v){status=selected?fail(e,409,"conflict: selected P2 receipt no longer succeeded"):200;goto done;}
    const char *job=vr_db_result_value(r,0,1,NULL),*hash=vr_db_result_value(r,0,2,NULL);
    if(n>KEY_MAX||memchr(v,0,n)||!key_valid(v)||!vr_publish_all_task_key_draft(p->task_id,v)||!uuid(job)||!hashstr(hash)){status=fail(e,501,"automatic P2 storage key/receipt not qualified");goto done;}
    memcpy(identity->job,job,37);memcpy(identity->digest,hash,65);
    *out=strndup(v,n);if(*out)status=200;
done:vr_db_result_free(r);return status;
}
static void trim(const char **s,size_t *n){size_t a,b;if(vr_management_trim_unicode_space(*s,*n,&a,&b)){*s+=a;*n=b;}}
static bool eql(const char *s,size_t n,const char *v){return strlen(v)==n&&!memcmp(s,v,n);}
static size_t chars(const char *s,size_t n){size_t count=0;int32_t i=0;while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return SIZE_MAX;++count;}return count;}
static size_t truncate_chars(const char *s,size_t n,size_t k){int32_t i=0;while(i<(int32_t)n&&k--){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return 0;}return (size_t)i;}
static char *shared_prefix(yyjson_val *p){
    const char *raw=getstr(p,"auto_dub_p2_prefix","");size_t n=strlen(raw);trim(&raw,&n);
    const char *fallback="【熟肉/中配】";
    if(!n||eql(raw,n,"【中配】")||eql(raw,n,"中配")||eql(raw,n,"【熟肉&中配】")||eql(raw,n,"熟肉&中配"))return strdup(fallback);
    if(n>=6&&!memcmp(raw,"【",3)&&!memcmp(raw+n-3,"】",3)){raw+=3;n-=6;trim(&raw,&n);}
    if(!n||chars(raw,n)>28)return strdup(fallback);
    int32_t i=0;while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)raw,i,(int32_t)n,cp);if(cp<0||u_charType(cp)==U_CONTROL_CHAR||cp==0x3010||cp==0x3011||cp=='\\')return strdup(fallback);}
    char *out=malloc(n+7);if(out)snprintf(out,n+7,"【%.*s】",(int)n,raw);return out;
}
static char *dub_title(const char *title,const char *prefix,const char *shared,bool dub){
    const char *base=title;size_t n=strlen(title);trim(&base,&n);
    const char *pre[]={shared,prefix,"【熟肉/中配】","【熟肉&中配】","【熟肉】","【中配】"};
    bool changed;do{changed=false;for(size_t i=0;i<6;i++){size_t k=strlen(pre[i]);if(k&&k<=n&&!memcmp(base,pre[i],k)){base+=k;n-=k;size_t a,b;if(vr_management_trim_unicode_space(base,n,&a,&b)){base+=a;n-=a;}changed=true;break;}}}while(changed);
    if(!n){base="视频";n=strlen(base);}
    const char *suffix="（中文配音）";size_t sl=strlen(suffix);if(!dub||(n>=sl&&!memcmp(base+n-sl,suffix,sl)))suffix="";
    size_t fixed=chars(shared,strlen(shared))+chars(suffix,strlen(suffix));size_t k=truncate_chars(base,n,fixed<80?80-fixed:0),total=strlen(shared)+k+strlen(suffix);
    char *out=malloc(total+1);if(out)snprintf(out,total+1,"%s%.*s%s",shared,(int)k,base,suffix);return out;
}

static bool addstr(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,const char *s){
    return yyjson_mut_obj_add_val(d,o,k,s?yyjson_mut_strcpy(d,s):yyjson_mut_null(d));
}
static bool putstr(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,const char *s){
    yyjson_mut_val *name=yyjson_mut_strcpy(d,k),*value=yyjson_mut_strcpy(d,s);
    return name&&value&&yyjson_mut_obj_put(o,name,value);
}

static int adjusted_metadata(const vr_publish_auto_parent *p,const char *raw,yyjson_val *profile,
     bool no_speech,bool has_bili,bool external,vr_auto_publish_tags_draft resolver,void *context,
     const atomic_bool *cancel,char **out,vr_error *e){
    *out=NULL;yyjson_doc *doc=read_doc(raw),*td=NULL;yyjson_mut_doc *d=yyjson_mut_doc_new(NULL),*a=yyjson_mut_doc_new(NULL);
    char *title=NULL,*explicit_tags=NULL,*tags=NULL;int status=500;
    yyjson_val *m=doc?yyjson_doc_get_root(doc):NULL;
    if(!yyjson_is_obj(m)||!d||!a){status=fail(e,501,"automatic draft missing typed metadata");goto done;}
    yyjson_mut_val *root=yyjson_val_mut_copy(d,m);if(!root)goto done;
    const char *prefix=getstr(profile,"publish_title_prefix",""),*original=getstr(m,"title","");
    size_t plen=strlen(prefix);
    if(no_speech&&plen&&!strncmp(original,prefix,plen)){
        const char *stripped=original+plen;size_t n=strlen(stripped);trim(&stripped,&n);title=strndup(stripped,n);
        if(!title||!putstr(d,root,"title",title))goto done;
    }
    if(has_bili){
        if(!resolver||!active(cancel)){status=fail(e,501,"automatic Bilibili tag resolution not qualified");goto done;}
        yyjson_mut_val *list=yyjson_mut_arr(a);if(!list)goto done;
        yyjson_val *taglist=yyjson_obj_get(m,"tags"),*tag;size_t i,n;const char *only=NULL;
        if(yyjson_is_arr(taglist))yyjson_arr_foreach(taglist,i,n,tag){
            const char *v=str(tag);if(v){if(!yyjson_mut_arr_append(list,yyjson_mut_strcpy(a,v)))goto done;only=v;}
        }
        if(yyjson_mut_arr_size(list)==1&&only&&!strcmp(only,"视频分享"))list=yyjson_mut_arr(a);
        if(!list)goto done;yyjson_mut_doc_set_root(a,list);
        size_t length=0;explicit_tags=yyjson_mut_write(a,0,&length);if(!explicit_tags||length>MAX)goto done;
        yyjson_val *tid=yyjson_obj_get(m,"typeid");
        uint32_t value=yyjson_is_uint(tid)?(uint32_t)yyjson_get_uint(tid):0;
        if(yyjson_is_sint(tid)&&yyjson_get_sint(tid)>=0)value=(uint32_t)yyjson_get_sint(tid);
        status=resolver(context,p,value,title?title:original,getstr(m,"desc",""),external,explicit_tags,cancel,&tags,e);
        if(status!=200)goto done;
        td=read_doc(tags);yyjson_val *tr=td?yyjson_doc_get_root(td):NULL;
        if(!yyjson_is_arr(tr)){status=fail(e,501,"automatic Bilibili tag receipt not qualified");goto done;}
        yyjson_arr_foreach(tr,i,n,tag)if(!str(tag)){status=fail(e,501,"automatic Bilibili tag receipt not qualified");goto done;}
        yyjson_mut_val *name=yyjson_mut_strcpy(d,"tags"),*value_copy=yyjson_val_mut_copy(d,tr);
        if(!name||!value_copy||!yyjson_mut_obj_put(root,name,value_copy)){status=500;goto done;}
    }
    yyjson_mut_doc_set_root(d,root);size_t length=0;*out=yyjson_mut_write(d,0,&length);
    if(!*out||!length||length>MAX){free(*out);*out=NULL;status=fail(e,501,"automatic draft metadata exceeds bounds");goto done;}
    status=200;
done:free(title);free(explicit_tags);free(tags);yyjson_doc_free(doc);yyjson_doc_free(td);yyjson_mut_doc_free(d);yyjson_mut_doc_free(a);return status;
}
static bool putpart(yyjson_mut_doc *d,yyjson_mut_val *arr,const char *key,const char *title){
    yyjson_mut_val *part=yyjson_mut_obj(d),*video=yyjson_mut_obj(d);
    return part&&video&&addstr(d,video,"type","storage")&&addstr(d,video,"key",key)&&
      yyjson_mut_obj_add_val(d,part,"video",video)&&addstr(d,part,"title",title)&&yyjson_mut_arr_append(arr,part);
}
static int body(yyjson_val *snapshot_root,const vr_auto_publish_selection *s,bool has_bili,
    const char *meta,const char *author,const char *dub,char **out,vr_error *e){
    *out=NULL;yyjson_doc *md=read_doc(meta);yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    char *shared=NULL,*prefix=NULL,*title1=NULL,*title2=NULL,*normal=NULL,*social_desc=NULL;yyjson_doc *nd=NULL;
    int status=500;const char *video=getstr(snapshot_root,"video",NULL),*cover=NULL;
    yyjson_val *profile=yyjson_obj_get(snapshot_root,"profile");
    if(yyjson_get_bool(yyjson_obj_get(profile,"publish_use_youtube_cover")))
        cover=getstr(snapshot_root,"cover",NULL);
    if(!key_valid(video)||(cover&&!key_valid(cover))){status=fail(e,501,"automatic media key not qualified");goto done;}
    if(!md||!yyjson_is_obj(yyjson_doc_get_root(md))||!d){status=fail(e,501,"automatic metadata not qualified");goto done;}
    yyjson_val *m=yyjson_doc_get_root(md);const char *main_title=getstr(m,"title","");
    if(dub){
        const char *original_prefix=getstr(profile,"publish_title_prefix","【熟肉】");
        size_t pn=strlen(original_prefix),tn=strlen(main_title);const char *t=main_title;trim(&t,&tn);if(!tn){status=fail(e,400,"invalid input: automatic P2 requires original title");goto done;}
        trim(&original_prefix,&pn);prefix=strndup(original_prefix,pn);shared=shared_prefix(profile);
        if(!prefix||!shared)goto done;
        title1=dub_title(main_title,prefix,shared,false);title2=dub_title(main_title,prefix,shared,true);
        if(!title1||!title2)goto done;
    }
    yyjson_mut_val *root=yyjson_mut_obj(d),*platforms=yyjson_mut_arr(d),*accounts=yyjson_mut_obj(d),
      *metas=yyjson_mut_obj(d),*parts=dub?yyjson_mut_arr(d):yyjson_mut_null(d);
    if(!root||!platforms||!accounts||!metas||!parts)goto done;
    if(dub&&(!putpart(d,parts,video,title1)||!putpart(d,parts,dub,title2)))goto done;
    for(size_t i=0;i<s->count;i++){
        const char *platform=s->targets[i];const char *account=getstr(yyjson_obj_get(snapshot_root,"accounts"),platform,NULL);
        if(!yyjson_mut_arr_append(platforms,yyjson_mut_strcpy(d,platform)))goto done;
        yyjson_mut_doc *tmp=yyjson_mut_doc_new(NULL);if(!tmp)goto done;yyjson_mut_val *obj=yyjson_val_mut_copy(tmp,m);
        bool ok=obj!=NULL;
        const bool bili=!strcmp(platform,"bilibili");
        if(!bili){
            if(!uuid(account)){yyjson_mut_doc_free(tmp);char msg[100];snprintf(msg,sizeof(msg),"conflict: no active validated account for %s",platform);status=fail(e,409,msg);goto done;}
            ok=ok&&addstr(d,accounts,platform,account);
            if(!strcmp(platform,"douyin")){
                const char *a=author;size_t n=strlen(author);trim(&a,&n);
                if(n){size_t z=strlen("原作者：");social_desc=malloc(z+n+1);
                    if(social_desc){memcpy(social_desc,"原作者：",z);memcpy(social_desc+z,a,n);social_desc[z+n]=0;}
                    ok=ok&&social_desc&&putstr(tmp,obj,"desc",social_desc);}
            }
        }
        if(ok)yyjson_mut_doc_set_root(tmp,obj);
        size_t n=0;char *raw=ok?yyjson_mut_write(tmp,0,&n):NULL;yyjson_mut_doc_free(tmp);
        if(!raw||!n||n>MAX){free(raw);status=500;goto done;}
        if(bili){status=vr_publish_meta_normalize_json(raw,n,&normal,e)?200:400;}
        else status=vr_sau_normalize_meta_prepared(platform,raw,n,&normal,e);
        free(raw);if(status!=200||!normal){if(status==200)status=500;goto done;}nd=read_doc(normal);
        yyjson_mut_val *nm=nd?yyjson_val_mut_copy(d,yyjson_doc_get_root(nd)):NULL;
        if(!nm||(bili&&dub&&!putstr(d,nm,"title",title1))||!yyjson_mut_obj_add_val(d,metas,platform,nm)){status=500;goto done;}
        yyjson_doc_free(nd);nd=NULL;free(normal);normal=NULL;free(social_desc);social_desc=NULL;status=500;
    }
    if(!yyjson_mut_obj_add_val(d,root,"platforms",platforms)||!yyjson_mut_obj_add_val(d,root,"account_ids",accounts)||
       !yyjson_mut_obj_add_val(d,root,"platform_meta",metas)||!yyjson_mut_obj_add_val(d,root,"video_parts",parts)||
       !addstr(d,root,"video_key",video)||!addstr(d,root,"cover_key",cover)||
       !addstr(d,root,"typeid_mode",has_bili?getstr(profile,"publish_typeid_mode","meta"):NULL)||
       !addstr(d,root,"account_id",NULL)||!addstr(d,root,"meta",NULL)||
       !yyjson_mut_obj_add_val(d,root,"platform_options",yyjson_mut_obj(d))||
       !yyjson_mut_obj_add_bool(d,root,"skip_review",false)||!yyjson_mut_obj_add_bool(d,root,"force_retry",false)||
       !yyjson_mut_obj_add_bool(d,root,"fresh_batch",false)){status=500;goto done;}
    yyjson_mut_doc_set_root(d,root);size_t length=0;*out=yyjson_mut_write(d,0,&length);
    if(!*out||!length||length>MAX){free(*out);*out=NULL;status=fail(e,501,"automatic publication body exceeds bounds");goto done;}
    status=200;
done:
    free(shared);free(prefix);free(title1);free(title2);free(normal);free(social_desc);yyjson_doc_free(nd);yyjson_doc_free(md);yyjson_mut_doc_free(d);
    return status;
}
static int profile_prepare_core(vr_db_pool *db,const vr_publish_auto_parent *p,
    bool mixed,bool direct,vr_auto_publish_metadata_draft metadata,vr_auto_publish_tags_draft resolver,void *context,
    const vr_publish_all_proof_adapters *proof,const atomic_bool *cancel,vr_auto_profile_prepared *out,vr_error *e){
    if(!out||out->body||out->snapshot||out->p2_key||out->p2_job[0]||out->p2_digest[0])return fail(e,501,"automatic preparation output must be empty");memset(out,0,sizeof(*out));
#if !defined(VR_ENABLE_QUALIFIED_DYNAMIC_PROFILE_PUBLICATION) || VR_ENABLE_QUALIFIED_DYNAMIC_PROFILE_PUBLICATION != 1
    return fail(e,501,"dynamic automatic publication not qualified");
#endif
    if(!db||!p||!active(cancel))return fail(e,503,"automatic publication canceled");
    char *raw=NULL,*again=NULL,*meta=NULL,*adjusted=NULL,*author=NULL,*dub=NULL,*dub_again=NULL;yyjson_doc *doc=NULL;
    p2_identity selected_identity={0},again_identity={0};int status=snapshot(db,NULL,p,&raw,e);if(status!=200)goto done;
    doc=read_doc(raw);if(!doc){status=500;goto done;}yyjson_val *r=yyjson_doc_get_root(doc),*profile=yyjson_obj_get(r,"profile"),*over=yyjson_obj_get(r,"overrides");
    vr_auto_publish_selection s;status=selection(profile,over,&s,e);if(status!=200)goto done;
    out->branch=vr_auto_publish_branch_draft(&s,mixed,direct);
    if(out->branch==VR_AUTO_SKIP){out->snapshot=raw;raw=NULL;status=200;goto done;}
    if(!yyjson_get_bool(yyjson_obj_get(r,"authorized"))){status=fail(e,409,"conflict: automatic publication requires authorized unstopped source");goto done;}
    if(out->branch!=VR_AUTO_MIXED){status=fail(e,501,"direct Bilibili or remote automatic publication runtime held");goto done;}
    bool has_bili=false;for(size_t i=0;i<s.count;i++)has_bili|=!strcmp(s.targets[i],"bilibili");
    bool no_speech=yyjson_get_bool(yyjson_obj_get(r,"no_speech"));
    const char *metadata_key=getstr(r,"meta_key",NULL);
    if((metadata_key&&(!key_valid(metadata_key)||!vr_publish_all_task_key_draft(p->task_id,metadata_key)))||!metadata){status=fail(e,501,"automatic source metadata adapter not qualified");goto done;}
    if(!active(cancel)){status=fail(e,503,"automatic publication canceled");goto done;}
    if(proof&&metadata_key){
        status=proof->media_stage(proof->media_context,p->task_id,VR_PUBLISH_MEDIA_METADATA,metadata_key,NULL,0,cancel,e);if(status!=200)goto done;
    }
    status=metadata(context,p,has_bili,metadata_key,cancel,&meta,&author,e);
    if(status!=200)goto done;
    if(!meta||!author||strlen(meta)>MAX||strlen(author)>MAX){status=fail(e,501,"automatic metadata receipt not qualified");goto done;}
    status=adjusted_metadata(p,meta,profile,no_speech,has_bili,yyjson_get_bool(yyjson_obj_get(r,"external")),resolver,context,cancel,&adjusted,e);
    if(status!=200)goto done;
    for(size_t i=0;i<s.count;i++)if(strcmp(s.targets[i],"bilibili")&&!uuid(getstr(yyjson_obj_get(r,"accounts"),s.targets[i],NULL))){
        char msg[100];snprintf(msg,sizeof(msg),"conflict: no active validated account for %s",s.targets[i]);status=fail(e,409,msg);goto done;
    }
    /* Original selects P2 after metadata/account discovery. Invalid selected
     * UUID must fail even if profile auto_dub_p2 is false. */
    yyjson_val *selected=yyjson_obj_get(over,"auto_publish_dubbing_job_id");
    char normalized[37];const char *chosen=NULL;
    if(selected&&!yyjson_is_null(selected)){
        const char *v=str(selected);
        if(!v||!vr_subtitle_uuid(v,strlen(v),normalized)){status=fail(e,400,"invalid input: invalid selected automatic P2 job");goto done;}
        chosen=normalized;
        if(!has_bili||no_speech){status=fail(e,409,"conflict: selected P2 incompatible with current targets or no-speech source");goto done;}
    }
    if(has_bili&&!no_speech&&(chosen||yyjson_get_bool(yyjson_obj_get(profile,"auto_dub_p2")))){
        status=p2(db,NULL,p,chosen,&dub,&selected_identity,e);if(status!=200)goto done;
    }
    if(!active(cancel)){status=fail(e,503,"automatic publication canceled");goto done;}
    const char *vkey=getstr(r,"video",NULL),*ckey=yyjson_get_bool(yyjson_obj_get(profile,"publish_use_youtube_cover"))?getstr(r,"cover",NULL):NULL;
    if(!vkey){status=fail(e,404,"resource not found: task video_final asset missing for SAU publication");goto done;}
    if(!vr_publish_all_task_key_draft(p->task_id,vkey)||(ckey&&!vr_publish_all_task_key_draft(p->task_id,ckey))){status=fail(e,409,"conflict: automatic publication media key not owned by task");goto done;}
    if(proof&&dub){status=proof->media_stage(proof->media_context,p->task_id,VR_PUBLISH_MEDIA_DUB,dub,NULL,0,cancel,e);if(status!=200)goto done;}
    status=body(r,&s,has_bili,adjusted,author,dub,&out->body,e);if(status!=200)goto done;
    /* Same selection, account choice, media keys and parent before release.
     * Final lock-bound snapshot comparison remains required at B118. */
    status=snapshot(db,NULL,p,&again,e);if(status!=200)goto done;
    if(strcmp(raw,again)){status=fail(e,409,"conflict: automatic publication policy or asset selection changed");goto done;}
    if(has_bili&&!no_speech&&(chosen||yyjson_get_bool(yyjson_obj_get(profile,"auto_dub_p2")))){
        status=p2(db,NULL,p,chosen,&dub_again,&again_identity,e);if(status!=200)goto done;
        if((!dub)!=(!dub_again)||(dub&&(strcmp(dub,dub_again)||strcmp(selected_identity.job,again_identity.job)||strcmp(selected_identity.digest,again_identity.digest)))){status=fail(e,409,"conflict: automatic P2 receipt changed");goto done;}
    }
    out->snapshot=raw;raw=NULL;out->p2_key=dub;dub=NULL;memcpy(out->p2_job,selected_identity.job,37);memcpy(out->p2_digest,selected_identity.digest,65);status=200;
done:
    if(status!=200){vr_auto_publish_branch branch=out->branch;vr_auto_profile_prepared_clear(out);out->branch=branch;}
    free(raw);free(again);free(meta);free(adjusted);free(author);free(dub);free(dub_again);yyjson_doc_free(doc);return status;
}

int vr_auto_profile_prepare_draft(vr_db_pool *db,const vr_publish_auto_parent *p,
    bool mixed,bool direct,vr_auto_publish_metadata_draft metadata,vr_auto_publish_tags_draft resolver,void *context,
    const atomic_bool *cancel,vr_auto_profile_prepared *out,vr_error *e){
    (void)db;(void)p;(void)mixed;(void)direct;(void)metadata;(void)resolver;(void)context;(void)cancel;
    if(!out||out->body||out->snapshot||out->p2_key||out->p2_job[0]||out->p2_digest[0])
        return fail(e,501,"automatic preparation output must be empty");
    return fail(e,501,"automatic preparation requires private locked media scope");
}
typedef struct {vr_db_pool *db;const vr_auto_profile_prepared *prepared;} recheck_ctx;
static int snapshot_recheck(void *context,vr_db_transaction *tx,const vr_publish_auto_parent *p,const atomic_bool *cancel,vr_error *e){
    recheck_ctx *c=context;char *again=NULL,*dub=NULL;yyjson_doc *doc=NULL;int status=500;p2_identity identity={0};
    if(!active(cancel))return fail(e,503,"automatic publication canceled");
    status=snapshot(tx?NULL:c->db,tx,p,&again,e);if(status!=200)goto done;
    if(strcmp(again,c->prepared->snapshot)){status=fail(e,409,"conflict: automatic publication policy or asset selection changed");goto done;}
    doc=read_doc(again);if(!doc){status=500;goto done;}yyjson_val *r=yyjson_doc_get_root(doc),*profile=yyjson_obj_get(r,"profile"),*o=yyjson_obj_get(r,"overrides");
    vr_auto_publish_selection s;status=selection(profile,o,&s,e);if(status!=200)goto done;
    bool has_bili=false;for(size_t i=0;i<s.count;i++)has_bili|=!strcmp(s.targets[i],"bilibili");
    const char *id=getstr(o,"auto_publish_dubbing_job_id",NULL),*chosen=NULL;char canonical[37];
    if(id){if(!vr_subtitle_uuid(id,strlen(id),canonical)){status=fail(e,409,"conflict: selected P2 receipt changed");goto done;}chosen=canonical;}
    if(has_bili&&!yyjson_get_bool(yyjson_obj_get(r,"no_speech"))&&(chosen||yyjson_get_bool(yyjson_obj_get(profile,"auto_dub_p2")))){
        status=p2(tx?NULL:c->db,tx,p,chosen,&dub,&identity,e);if(status!=200)goto done;
    }
    if((!dub)!=(!c->prepared->p2_key)||(dub&&(strcmp(dub,c->prepared->p2_key)||strcmp(identity.job,c->prepared->p2_job)||strcmp(identity.digest,c->prepared->p2_digest)))){status=fail(e,409,"conflict: automatic P2 receipt changed");goto done;}
    status=200;
done:free(again);free(dub);yyjson_doc_free(doc);return status;
}
static int recheck(void *context,const vr_publish_auto_parent *p,const atomic_bool *cancel,vr_error *e){
    return snapshot_recheck(context,NULL,p,cancel,e);
}
static bool one_locked(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,args,&r,e)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);return ok;
}
static int locked_recheck(void *context,vr_db_transaction *tx,const vr_publish_auto_parent *p,const atomic_bool *cancel,vr_error *e){
    recheck_ctx *c=context;yyjson_doc *d=c?read_doc(c->prepared->snapshot):NULL;int rc=500;
    if(!d||!tx||!active(cancel)){yyjson_doc_free(d);return fail(e,501,"automatic locked policy proof not qualified");}
    yyjson_val *r=yyjson_doc_get_root(d),*profile=yyjson_obj_get(r,"profile"),*over=yyjson_obj_get(r,"overrides");
    const char *ph=getstr(r,"profile_digest",NULL),*ch=getstr(r,"config_digest",NULL);
    if(!hashstr(ph)||!hashstr(ch)){rc=fail(e,501,"automatic locked policy digest not qualified");goto done;}
    char gen[32];snprintf(gen,sizeof(gen),"%d",p->generation);const char *w[]={p->workflow_id,p->task_id,gen,ch};
    if(!one_locked(tx,"SELECT id FROM vr2_workflows WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::integer"
       " AND state='running' AND current_stage='publish' AND NOT (configuration?'after_render_publish')"
       " AND encode(sha256(convert_to(configuration::text,'UTF8')),'hex')=$4 FOR UPDATE",4,w,e)){
        rc=fail(e,409,"conflict: automatic publication configuration changed");goto done;
    }
    /* Missing settings row cannot be predicate-locked by a row lock.
     * Hold the mixed branch in this unusual case rather than assuming {}. */
    if(!one_locked(tx,"SELECT key FROM app_settings WHERE key='subtitle.auto_profile' AND encode(sha256(convert_to(value_json::text,'UTF8')),'hex')=$1 FOR SHARE",1,&ph,e)){
        rc=fail(e,409,"conflict: automatic publication profile absent or changed");goto done;
    }
    const char *sub=getstr(r,"subtitle_id",NULL),*sd=getstr(r,"subtitle_digest",NULL);
    if(sub){
        const char *params[]={sub,p->workflow_id,sd};
        if(!uuid(sub)||!hashstr(sd)||!one_locked(tx,"SELECT id FROM vr2_jobs WHERE id=$1::uuid AND workflow_id=$2::uuid AND stage='subtitle' AND state='succeeded' AND encode(sha256(convert_to(result::text,'UTF8')),'hex')=$3 FOR UPDATE",3,params,e)){
            rc=fail(e,409,"conflict: automatic subtitle receipt changed");goto done;}
    }
    vr_auto_publish_selection s;rc=selection(profile,over,&s,e);if(rc!=200)goto done;
    for(size_t i=0;i<s.count;i++)if(strcmp(s.targets[i],"bilibili")){
        const char *account=getstr(yyjson_obj_get(r,"accounts"),s.targets[i],NULL),*params[]={account,s.targets[i]};
        if(!uuid(account)||!one_locked(tx,"SELECT id FROM accounts WHERE id=$1::uuid AND platform::text=$2 AND is_active AND check_state='valid' FOR UPDATE",2,params,e)){
            rc=fail(e,409,"conflict: automatic publication account changed");goto done;}
    }
    /* Recompute exact bounded projection and lock the exact P2 physical
     * receipt using this same tx, never a pool checkout. */
    rc=snapshot_recheck(context,tx,p,cancel,e);
done:yyjson_doc_free(d);return rc;
}
static bool env_true(const char *key){const char *v=getenv(key);return v&&!strcmp(v,"true");}
int vr_auto_profile_admit_draft(vr_db_pool *db,const vr_config *cfg,const vr_publish_auto_parent *p,
    bool mixed,bool direct,vr_auto_publish_metadata_draft metadata,vr_auto_publish_tags_draft resolver,void *context,
    const vr_publish_all_proof_adapters *proof,const atomic_bool *cancel,
    vr_auto_publish_branch *branch,char **response,vr_error *e){
    if(!branch||!response||*response)return fail(e,501,"automatic admission output must be empty");
    *branch=VR_AUTO_SKIP;
#if !defined(VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK) || VR_ENABLE_QUALIFIED_LOCKED_PUBLICATION_RECHECK != 1 || !defined(VR_ENABLE_QUALIFIED_DYNAMIC_PROFILE_PUBLICATION) || VR_ENABLE_QUALIFIED_DYNAMIC_PROFILE_PUBLICATION != 1 || !defined(VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION) || VR_ENABLE_QUALIFIED_AUTOMATIC_PUBLICATION != 1 || !defined(VR_ENABLE_QUALIFIED_PUBLISH_ALL_PREPARATION) || VR_ENABLE_QUALIFIED_PUBLISH_ALL_PREPARATION != 1
    return fail(e,501,"dynamic automatic admission not qualified");
#endif
    if(!cfg||!p||!proof||!proof->media_context||!proof->media_stage||!proof->media_locked||direct!=cfg->native_bilibili_allowed||mixed!=(env_true("VIDEOROLL_V2_NATIVE_OUTBOX_ONLY")&&env_true("VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH")&&env_true("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH")))
        return fail(e,501,"automatic publication runtime policy not qualified");
    int authority=vr_publish_media_locked_runtime_verify_draft(proof,db,cfg,p->task_id,cancel,e);if(authority!=200)return authority;
    vr_auto_profile_prepared prepared={0};
    int status=profile_prepare_core(db,p,mixed,direct,metadata,resolver,context,proof,cancel,&prepared,e);
    *branch=prepared.branch;if(status!=200)goto done;
    if(prepared.branch==VR_AUTO_SKIP)goto done; /* caller owns durable skip, no invented batch */
    if(prepared.branch!=VR_AUTO_MIXED||!prepared.body){status=fail(e,501,"automatic mixed publication not qualified");goto done;}
    recheck_ctx c={db,&prepared};
    status=vr_publish_all_prepare_auto_locked_draft(db,cfg,p,prepared.body,strlen(prepared.body),proof,recheck,locked_recheck,&c,cancel,response,e);
done:vr_auto_profile_prepared_clear(&prepared);return status;
}
