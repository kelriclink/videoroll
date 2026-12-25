#include "videoroll/bilibili_settings.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define LIMIT (2U*1024U*1024U)
static const char baseline[] =
    "{\"title\":\"示例标题\",\"desc\":\"示例简介（请包含来源/授权说明）\",\"tags\":[],"
    "\"typeid\":17,\"copyright\":1,\"source\":\"\",\"dtime\":null,\"dynamic\":\"\","
    "\"desc_format_id\":9999,\"desc_v2\":null,\"recreate\":-1,\"interactive\":0,"
    "\"act_reserve_create\":0,\"no_reprint\":1,\"no_disturbance\":0,"
    "\"subtitle\":{\"open\":0,\"lan\":\"\"},\"dolby\":0,\"lossless_music\":0,"
    "\"up_selection_reply\":false,\"up_close_reply\":false,\"up_close_danmu\":false,"
    "\"web_os\":3,\"is_only_self\":null,\"topic_id\":null,\"mission_id\":null,"
    "\"is_360\":null,\"neutral_mark\":null,\"human_type2\":null}";
static bool fail(vr_error *e,const char *message) {
    vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"%s",message); return false;
}
static bool merge(vr_json_document *out,const vr_json_document *src,vr_json_value obj,bool *bad_key,vr_error *e) {
    for(size_t i=0;i<vr_json_value_size(src,obj);i++){
        const char *key; size_t len; vr_json_value v;
        if (!vr_json_object_entry_at(src,obj,i,&key,&len,&v)) return false;
        /* PostgreSQL jsonb rejects U+0000. Never truncate a raw JSON key
         * through the C-string helper; continue validation first as in Rust. */
        if(memchr(key,0,len)){*bad_key=true;continue;}
        char *name=malloc(len+1U);
        if (!name) {vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"allocation failed");return false;}
        memcpy(name,key,len);name[len]=0;
        bool ok=vr_json_object_copy_value_last(out,name,src,v,e);
        free(name); if(!ok)return false;
    }
    return true;
}
static bool trim(const char **s,size_t *n) {
    size_t start,len;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&len))return false;
    *s+=start;*n=len;return true;
}
static bool tag_add(const char **tags,size_t *sizes,size_t *count,const char *s,size_t n,vr_error *e) {
    if(!trim(&s,&n))return false;
    if(!n)return true;
    for(size_t i=0;i<*count;i++)if(sizes[i]==n&&!memcmp(tags[i],s,n))return true;
    if(*count==10U)return fail(e,"meta.tags limited to 10");
    tags[*count]=s;sizes[(*count)++]=n;return true;
}
static bool normalize(const vr_json_document *src,vr_json_value raw,bool legacy,vr_json_document **result,vr_error *e) {
    vr_json_document *out=NULL,*merged=NULL;
    char *serialized=NULL;size_t length=0;
    bool ok=false,bad_key=false;
    if(!vr_json_value_is_object(src,raw))return fail(e,"default_meta must be an object");
    if(!vr_json_parse(baseline,strlen(baseline),LIMIT,&out,e)||!merge(out,src,raw,&bad_key,e))goto done;
    if(!legacy){
        vr_json_value v;
        if(!vr_json_object_get_value(src,raw,"typeid")&&(v=vr_json_object_get_last_value(src,raw,"tid"))&&
            !vr_json_object_copy_value_last(out,"typeid",src,v,e))goto done;
        if(!vr_json_object_get_value(src,raw,"tags")){
            v=vr_json_object_get_last_value(src,raw,"tag");
            if(!v)v=vr_json_object_get_last_value(src,raw,"keywords");
            if(v&&!vr_json_object_copy_value_last(out,"tags",src,v,e))goto done;
        }
    }
    if(!vr_json_write(out,&serialized,&length,e)||!vr_json_parse(serialized,length,LIMIT,&merged,e))goto done;
    const char *s;size_t n;
    if(!vr_json_object_string(merged,"title",&s,&n)){fail(e,"meta.title is required");goto done;}
    if(!trim(&s,&n)){fail(e,"meta.title is required");goto done;}
    int32_t pos=0;size_t chars=0;
    while(pos<(int32_t)n){UChar32 ch; U8_NEXT((const uint8_t*)s,pos,(int32_t)n,ch);if(ch<0)goto done;chars++;}
    if(!chars||chars>80U){fail(e,"meta.title must contain 1–80 characters");goto done;}
    if(!vr_json_object_set_string(out,"title",s,n,e))goto done;
    int64_t value;
    if(!vr_json_object_i64(merged,"typeid",&value)||value<=0){fail(e,"meta.typeid must be positive");goto done;}
    const char *tags[10];size_t sizes[10],count=0;
    vr_json_value t=vr_json_object_get_value(merged,vr_json_root_value(merged),"tags");
    if(vr_json_value_is_array(merged,t)){
        size_t len=vr_json_value_size(merged,t);
        bool old_default=false;
        if(legacy&&len==1U&&vr_json_value_is_string(merged,vr_json_array_get_value(merged,t,0),&s,&n))
            old_default=(n==9U&&!memcmp(s,"videoroll",9U))||(n==12U&&!memcmp(s,"视频分享",12U));
        if(!old_default)
            for(size_t i=0;i<len;i++)if(vr_json_value_is_string(merged,vr_json_array_get_value(merged,t,i),&s,&n)&&!tag_add(tags,sizes,&count,s,n,e))goto done;
    }else if(vr_json_value_is_string(merged,t,&s,&n)){
        size_t start=0,i=0;
        while(i<n){size_t sep=s[i]==','?1U:(i+3U<=n&&!memcmp(s+i,"，",3U)?3U:0U);
            if(sep){if(!tag_add(tags,sizes,&count,s+start,i-start,e))goto done;i+=sep;start=i;}else i++;}
        if(!tag_add(tags,sizes,&count,s+start,n-start,e))goto done;
    }else if(!vr_json_value_is_null(merged,t)){fail(e,"meta.tags must be an array or comma-separated text");goto done;}
    if(!vr_json_object_set_string_array(out,"tags",tags,sizes,count,e))goto done;
    const char *fields[]={"desc","source","dynamic"};bool source_empty=false;
    for(size_t i=0;i<3U;i++){
        if(!vr_json_object_string(merged,fields[i],&s,&n)||!trim(&s,&n)){
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"meta.%s must be text",fields[i]);goto done;}
        if(i==1U)source_empty=n==0U;
        if(!vr_json_object_set_string(out,fields[i],s,n,e))goto done;
    }
    if(!vr_json_object_i64(merged,"copyright",&value)||(value!=1&&value!=2)){fail(e,"meta.copyright must be 1 or 2");goto done;}
    if(value==2&&source_empty){fail(e,"meta.source required for reposts");goto done;}
    if(!vr_json_object_i64(merged,"recreate",&value)||(value!=-1&&value!=1)||
       !vr_json_object_i64(merged,"no_reprint",&value)||(value!=0&&value!=1)||
       !vr_json_object_i64(merged,"no_disturbance",&value)||(value!=0&&value!=1)){
        fail(e,"invalid Bilibili metadata flags");goto done;}
    const char *aliases[]={"tid","tag","keywords","up_close_danmaku"};
    for(size_t i=0;i<4U;i++)if(vr_json_object_has(out,aliases[i])&&!vr_json_object_remove(out,aliases[i],e))goto done;
    if(bad_key){vr_error_set(e,VR_ERROR_INTERNAL,"invalid PostgreSQL jsonb key");goto done;}
    free(serialized);serialized=NULL;
    if(!vr_json_write(out,&serialized,&length,e)||!vr_json_parse(serialized,length,LIMIT,result,e))goto done;
    ok=true;
done:
    free(serialized);vr_json_document_free(merged);vr_json_document_free(out);return ok;
}
static bool view(vr_json_document *stored,char **response,vr_error *e){
    vr_json_document *meta=NULL,*out=NULL;bool ok=false;size_t n=0;
    vr_json_value raw=vr_json_object_get_value(stored,vr_json_root_value(stored),"default_meta");
    if(vr_json_value_is_object(stored,raw)){
        if(!normalize(stored,raw,true,&meta,e)&&e->code!=VR_ERROR_INVALID_ARGUMENT)goto done;
    }
    if(!meta&&!vr_json_parse(baseline,strlen(baseline),LIMIT,&meta,e))goto done;
    int64_t workers=4;
    if(!vr_json_object_i64(stored,"upload_workers",&workers))workers=4;
    workers=workers<1?1:workers>8?8:workers;
    bool ai=false,subtitle=true;
    if(!vr_json_object_bool(stored,"ai_activity_enabled",&ai))ai=false;
    if(!vr_json_object_bool(stored,"subtitle_sync_enabled",&subtitle))subtitle=true;
    ok=vr_json_parse("{}",2,LIMIT,&out,e)&&
       vr_json_object_copy_value(out,"default_meta",meta,vr_json_root_value(meta),e)&&
       vr_json_object_set_i64(out,"upload_workers",workers,e)&&
       vr_json_object_set_bool(out,"ai_activity_enabled",ai,e)&&
       vr_json_object_set_bool(out,"subtitle_sync_enabled",subtitle,e)&&vr_json_write(out,response,&n,e);
done:
    vr_json_document_free(meta);vr_json_document_free(out);return ok;
}
int vr_bilibili_settings(vr_db_pool *db,const char *body,size_t length,char **response,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *row=NULL;
    vr_json_document *input=NULL,*stored=NULL,*meta=NULL;
    char *data=NULL;size_t n=0;int status=500;bool changed=false;
    const char *keys[]={"default_meta","upload_workers","ai_activity_enabled","subtitle_sync_enabled"};
    *response=NULL;
    if(body){
        if(length>LIMIT){status=413;goto done;}
        if(!vr_json_parse(body,length,LIMIT,&input,e)){
            status=e->code==VR_ERROR_OUT_OF_MEMORY?500:400;
            if(status==400)vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid JSON body");
            goto done;}
        if(!vr_json_root_is_object(input)||!vr_json_object_has_only_keys(input,keys,4)){
            status=422;goto done;}
        for(size_t i=0;i<4U;++i)
            if(vr_json_object_key_count(input,keys[i])>1U){status=422;goto done;}
        int64_t workers=0;bool have_workers=false,have_meta=false;
        /* Rust deserializes the entire update before the handler, then checks
         * workers range, then normalizes the template. */
        for(size_t i=0;i<4U;i++){
            if(!vr_json_object_has(input,keys[i])||vr_json_object_is_null(input,keys[i]))continue;
            changed=true;
            if(i==0U)have_meta=true;
            else if(i==1U){have_workers=true;if(!vr_json_object_i64(input,keys[i],&workers)){status=422;goto done;}}
            else {bool flag;if(!vr_json_object_bool(input,keys[i],&flag)){status=422;goto done;}}
        }
        if(have_workers&&(workers<1||workers>8)){fail(e,"upload_workers must be 1..8");status=400;goto done;}
        if(have_meta&&!normalize(input,vr_json_object_get_value(input,vr_json_root_value(input),keys[0]),false,&meta,e)){
            status=e->code==VR_ERROR_INVALID_ARGUMENT?400:500;goto done;
        }
        if(!vr_db_transaction_begin(db,&tx,e))goto done;
        if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:bilibili.publish',0))",0,NULL,&row,e))goto done;
        vr_db_result_free(row);row=NULL;
        if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('bilibili.publish','{}'::jsonb,1) ON CONFLICT(key) DO NOTHING",0,NULL,&row,e))goto done;
        vr_db_result_free(row);row=NULL;
        if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='bilibili.publish' FOR UPDATE",0,NULL,&row,e))goto done;
    }else if(!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='bilibili.publish'),'{}'::jsonb)::text",0,NULL,&row,e))goto done;
    const char *value=vr_db_result_value(row,0,0,&n);
    if(!value||!vr_json_parse(value,n,LIMIT,&stored,e))goto done;
    vr_db_result_free(row);row=NULL;
    if(body&&!vr_json_root_is_object(stored)){vr_error_set(e,VR_ERROR_CONFLICT,"Bilibili settings are not an object");status=409;goto done;}
    if(body&&changed){
        for(size_t i=0;i<4U;i++){
            if(!vr_json_object_has(input,keys[i])||vr_json_object_is_null(input,keys[i]))continue;
            const vr_json_document *src=i==0U?meta:input;
            vr_json_value v=i==0U?vr_json_root_value(meta):vr_json_object_get_value(input,vr_json_root_value(input),keys[i]);
            if(!vr_json_object_copy_value(stored,keys[i],src,v,e))goto done;
        }
        if(!vr_json_write(stored,&data,&n,e)||
           !vr_db_transaction_query(tx,"UPDATE app_settings SET value_json=$1::jsonb,version=version+1,updated_at=now() WHERE key='bilibili.publish'",1,(const char *const[]){data},&row,e))goto done;
    }
    if(body&&changed){
        vr_json_document_free(stored);stored=NULL;
        if(!vr_json_parse(data,n,LIMIT,&stored,e))goto done;
    }
    if(!view(stored,response,e))goto done;
    if(tx){if(!vr_db_transaction_commit(tx,e)){tx=NULL;goto done;}tx=NULL;}
    status=200;
done:
    vr_db_result_free(row);if(tx)vr_db_transaction_rollback(tx);
    vr_json_document_free(input);vr_json_document_free(stored);vr_json_document_free(meta);free(data);
    if(status!=200){free(*response);*response=NULL;}
    return status;
}
