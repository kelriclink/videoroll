#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/config.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/model_provider.h"
#include "videoroll/secret_compat.h"
#include <yyjson.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>

#define SETTINGS_MAX (4U*1024U*1024U)
_Static_assert(SETTINGS_MAX==4194304U,"update GET SQL byte limit with SETTINGS_MAX");
/* Parity fixture checks every default against the canonical Rust JSON. */
static const char defaults[] =
    "{\"default_provider\":\"openai\","
    "\"default_target_lang\":\"zh\","
    "\"default_style\":\"口语自然\","
    "\"default_batch_size\":50,"
    "\"default_parallelism\":4,"
    "\"default_auto_shrink\":true,"
    "\"default_auto_recover\":true,"
    "\"default_merge_short_scenes\":true,"
    "\"default_share_memory\":true,"
    "\"default_resume_checkpoints\":true,"
    "\"summary_model_provider_id\":\"\","
    "\"summary_model_id\":\"\","
    "\"default_max_retries\":2,"
    "\"default_enable_summary\":true,"
    "\"index_temperature\":0,"
    "\"index_timeout_seconds\":120,"
    "\"index_max_tokens\":4096,"
    "\"index_batch_size\":12,"
    "\"index_context_chars\":6000,"
    "\"index_domain\":\"视频字幕\","
    "\"index_glossary\":\"\","
    "\"index_instruction\":\"\","
    "\"openai_api_key_set\":false,"
    "\"openai_base_url\":\"https://api.openai.com/v1\","
    "\"openai_model\":\"gpt-4o-mini\","
    "\"openai_temperature\":0.2,"
    "\"openai_timeout_seconds\":180,"
    "\"openai_max_retries\":3,"
    "\"openai_api_type\":\"openai\","
    "\"openai_enable_thinking\":false,"
    "\"cerebras_reasoning_effort\":\"medium\","
    "\"cerebras_reasoning_format\":\"parsed\","
    "\"rag_enabled\":false,"
    "\"rag_top_k\":8,"
    "\"rag_min_score\":0.68,"
    "\"rag_embedding_provider\":\"openai\","
    "\"rag_embedding_model\":\"text-embedding-3-small\","
    "\"rag_embedding_dimensions\":1536,"
    "\"rag_embedding_model_dir\":\"\","
    "\"rag_embedding_device\":\"openvino:CPU\","
    "\"rag_embedding_api_key_set\":false,"
    "\"rag_embedding_base_url\":\"https://api.openai.com/v1\","
    "\"rag_embedding_timeout_seconds\":60,"
    "\"rag_auto_discover_terms\":false,"
    "\"rag_auto_learn_terms\":false,"
    "\"rag_dictionary_enabled\":true,"
    "\"rag_dictionary_top_k\":8,"
    "\"rag_dictionary_min_quality\":0,"
    "\"rag_dictionary_auto_promote\":false,"
    "\"rag_wiki_enabled\":false,"
    "\"rag_search_enabled\":false,"
    "\"rag_search_url\":\"\","
    "\"rag_search_categories\":\"general\","
    "\"rag_search_engines\":\"\","
    "\"rag_search_fallback_engines\":\"bing,baidu\","
    "\"rag_search_language\":\"all\","
    "\"rag_search_safesearch\":0,"
    "\"rag_search_time_range\":\"\","
    "\"rag_search_pageno\":1,"
    "\"rag_domain\":\"\","
    "\"rag_agent_parallelism\":1,"
    "\"rag_agent_timeout_seconds\":120,"
    "\"rag_agent_skills_enabled\":false,"
    "\"rag_agent_builtin_skills_enabled\":true,"
    "\"rag_agent_user_skills_enabled\":true}";

static bool load_defaults(vr_json_document **out,vr_error *e) {
    const char *root=vr_config_embedding_model_root();
    return vr_json_parse(defaults,strlen(defaults),SETTINGS_MAX,out,e) &&
        vr_json_object_set_string(*out,"rag_embedding_model_dir",root,strlen(root),e);
}

static vr_json_value field(const vr_json_document *d,vr_json_value v,const char *k) {
    return vr_json_object_get_value(d,v,k);
}
static bool present(const vr_json_document *d,vr_json_value v) {
    double n;
    const char *s; size_t l;
    if (!v || vr_json_value_is_null(d,v)) return false;
    if (vr_json_value_number(d,v,&n)) return n!=0.0;
    if (vr_json_value_is_string(d,v,&s,&l)) return l>0;
    return true;
}
static const char *str(const vr_json_document *d,vr_json_value v,const char *fallback,size_t *n) {
    const char *s;
    if (vr_json_value_is_string(d,v,&s,n)) return s;
    *n=strlen(fallback); return fallback;
}
static bool copy(vr_json_document *out,const char *k,const vr_json_document *src,
                 vr_json_value v,vr_error *e) {
    return v?vr_json_object_copy_value(out,k,src,v,e):vr_json_object_set_null(out,k,e);
}
/* Rust GET view writes f64-valued fields, including integral values. Keep
 * the legacy base/PUT projection untouched and opaque JSON Value fields out
 * of this conversion. Extreme selected decimal parsing remains unqualified. */
static bool real_value(vr_json_document *out,const char *key,double number,vr_error *e) {
    if (!isfinite(number) || fabs(number)>1e308 ||
        (number!=0.0 && fabs(number)<1e-308)) {
        vr_error_set(e,VR_ERROR_INTERNAL,"translation settings real projection unavailable");
        return false;
    }
    yyjson_mut_doc *real=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=real?yyjson_mut_real(real,number):NULL;
    char *raw=NULL;size_t length=0;
    vr_json_document *converted=NULL;
    if (root) {
        yyjson_mut_doc_set_root(real,root);
        raw=yyjson_mut_write(real,0,&length);
    }
    bool okay=raw && vr_json_parse(raw,length,SETTINGS_MAX,&converted,e) &&
        copy(out,key,converted,vr_json_root_value(converted),e);
    free(raw);yyjson_mut_doc_free(real);vr_json_document_free(converted);
    return okay;
}
static bool get_real_defaults(vr_json_document *out,vr_error *e) {
    /* The original canonical defaults use real tokens for these six fields
     * (other real defaults already have a fraction). Later opaque overrides
     * are copied unchanged, including selected openai_timeout_seconds. */
    static const struct {const char *key;double number;} fields[]={
        {"index_temperature",0.0},{"index_timeout_seconds",120.0},
        {"openai_timeout_seconds",180.0},{"rag_embedding_timeout_seconds",60.0},
        {"rag_dictionary_min_quality",0.0},{"rag_agent_timeout_seconds",120.0}};
    for (size_t i=0;i<sizeof(fields)/sizeof(*fields);i++)
        if (!real_value(out,fields[i].key,fields[i].number,e)) return false;
    return true;
}
static bool equals(const vr_json_document *d,vr_json_value v,const char *s,size_t n) {
    const char *t; size_t len;
    return vr_json_value_is_string(d,v,&t,&len) && len==n && !memcmp(t,s,n);
}
static void trim(const char **s,size_t *n) {
    size_t start=0,len=0;
    if (vr_management_trim_unicode_space(*s,*n,&start,&len)) { *s+=start;*n=len; }
}
static size_t char_limit(const char *s,size_t n,int limit) {
    int32_t i=0;
    for (int c=0;i<(int32_t)n && c<limit;c++) {
        UChar32 cp; U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if (cp<0) break;
    }
    return (size_t)i;
}
static char *lower(UCaseMap *cm,const char *s,size_t n) {
    UErrorCode status=U_ZERO_ERROR;
    int32_t len=ucasemap_utf8ToLower(cm,NULL,0,s,(int32_t)n,&status);
    if (status!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return NULL;
    char *out=malloc((size_t)len+1);
    if (!out) return NULL;
    status=U_ZERO_ERROR;
    len=ucasemap_utf8ToLower(cm,out,len+1,s,(int32_t)n,&status);
    if (U_FAILURE(status)) { free(out); return NULL; }
    out[len]='\0'; return out;
}
/* Rust normalizes whitespace inside each comma/newline term, lowercases full
 * normalized term before deduplication, then truncates display to 80 scalars. */
static bool csv(vr_json_document *out,const char *key,const char *s,size_t n,
                const char *fallback,vr_error *e) {
    if (!n) { s=fallback; n=strlen(fallback); }
    UErrorCode status=U_ZERO_ERROR;
    UCaseMap *cm=ucasemap_open("root",0,&status);
    if (U_FAILURE(status)) return false;
    char *seen[20]={0}; size_t count=0; char result[20*321+1]={0}; size_t used=0;
    char *term=malloc(n+1); bool okay=term!=NULL;
    for (size_t start=0;okay && start<=n && count<20;) {
        size_t end=start;
        while (end<n && s[end]!=',' && s[end]!='\n') end++;
        size_t len=0; bool gap=false;
        int32_t i=(int32_t)start;
        while (i<(int32_t)end) {
            int32_t prior=i; UChar32 cp;
            U8_NEXT((const uint8_t *)s,i,(int32_t)end,cp);
            if (cp<0) { okay=false; break; }
            if (u_isUWhiteSpace(cp)) { if (len) gap=true; continue; }
            if (gap) { term[len++]=' '; gap=false; }
            memcpy(term+len,s+prior,(size_t)(i-prior)); len+=(size_t)(i-prior);
        }
        if (okay && len) {
            term[len]='\0';
            char *key_lower=lower(cm,term,len);
            if (!key_lower) { okay=false; break; }
            bool duplicate=false;
            for (size_t j=0;j<count;j++) if (!strcmp(seen[j],key_lower)) duplicate=true;
            if (duplicate) free(key_lower);
            else {
                seen[count++]=key_lower;
                if (used) result[used++]=',';
                size_t take=char_limit(term,len,80);
                memcpy(result+used,term,take); used+=take;
            }
        }
        if (end==n) break;
        start=end+1;
    }
    if (okay) okay=vr_json_object_set_string(out,key,result,used,e);
    for (size_t j=0;j<count;j++) free(seen[j]);
    free(term); ucasemap_close(cm); return okay;
}
static bool normalized_url(vr_json_document *out,const char *s,size_t n,vr_error *e) {
    trim(&s,&n);
    if (!n) return true;
    char *raw=malloc(n+12);
    if (!raw) return false;
    memcpy(raw,s,n); raw[n]='\0';
    if (!strstr(raw,"://")) { memmove(raw+8,raw,n+1); memcpy(raw,"https://",8); n+=8; }
    while (n && raw[n-1]=='/') raw[--n]='\0';
    const char *scheme=strstr(raw,"://");
    if (!scheme || !strchr(scheme+3,'/')) { memcpy(raw+n,"/v1",4);n+=3; }
    bool okay=vr_json_object_set_string(out,"rag_embedding_base_url",raw,n,e);
    free(raw);return okay;
}
static bool base_view(vr_json_document *out,const vr_json_document *d,bool typed_real,vr_error *e) {
    vr_json_value r=vr_json_root_value(d);
    if (!vr_json_value_is_object(d,r)) return true;
    static const char *const picks[]={"default_provider","default_target_lang","default_style",
        "summary_model_provider_id","summary_model_id","index_domain","index_glossary","index_instruction",
        "rag_embedding_provider","rag_embedding_model","rag_embedding_model_dir","rag_embedding_device",
        "rag_search_url","rag_domain"};
    static const char *const ints[]={"default_batch_size","default_parallelism","default_max_retries",
        "index_max_tokens","index_batch_size","index_context_chars","rag_top_k","rag_embedding_dimensions",
        "rag_dictionary_top_k","rag_agent_parallelism"};
    static const char *const bools[]={"default_enable_summary","default_auto_shrink","default_auto_recover",
        "default_merge_short_scenes","default_share_memory","default_resume_checkpoints","rag_enabled",
        "rag_auto_discover_terms","rag_auto_learn_terms","rag_dictionary_enabled","rag_dictionary_auto_promote",
        "rag_wiki_enabled","rag_search_enabled","rag_agent_skills_enabled","rag_agent_builtin_skills_enabled",
        "rag_agent_user_skills_enabled"};
    static const char *const nums[]={"rag_min_score","rag_dictionary_min_quality","rag_agent_timeout_seconds",
        "index_timeout_seconds"};
    for (size_t i=0;i<sizeof(picks)/sizeof(*picks);i++) {
        vr_json_value v=field(d,r,picks[i]); if (present(d,v) && !copy(out,picks[i],d,v,e)) return false;
    }
    for (size_t i=0;i<sizeof(ints)/sizeof(*ints);i++) {
        int64_t v; if (vr_json_value_i64(d,field(d,r,ints[i]),&v) && v && !vr_json_object_set_i64(out,ints[i],v,e)) return false;
    }
    for (size_t i=0;i<sizeof(bools)/sizeof(*bools);i++) {
        bool v; if (vr_json_value_is_bool(d,field(d,r,bools[i]),&v) && !vr_json_object_set_bool(out,bools[i],v,e)) return false;
    }
    for (size_t i=0;i<sizeof(nums)/sizeof(*nums);i++) {
        vr_json_value v=field(d,r,nums[i]); double n;
        if (vr_json_value_number(d,v,&n) && n!=0.0 &&
            !(typed_real?real_value(out,nums[i],n,e):copy(out,nums[i],d,v,e))) return false;
    }
    vr_json_value temp=field(d,r,"index_temperature");
    if (temp && !vr_json_value_is_null(d,temp) && !copy(out,"index_temperature",d,temp,e)) return false;
    static const char *const csv_keys[]={"rag_search_categories","rag_search_engines","rag_search_fallback_engines"};
    static const char *const fallbacks[]={"general","","bing,baidu"};
    for (size_t i=0;i<3;i++) {
        size_t n;const char *s=str(d,field(d,r,csv_keys[i]),"",&n);
        if (!csv(out,csv_keys[i],s,n,fallbacks[i],e)) return false;
    }
    size_t n; const char *s=str(d,field(d,r,"rag_search_language"),"all",&n);
    if (!n) { s="all"; n=3; }
    trim(&s,&n);
    if (!vr_json_object_set_string(out,"rag_search_language",s,char_limit(s,n,32),e)) return false;
    s=str(d,field(d,r,"rag_search_time_range"),"",&n);trim(&s,&n);
    const char *range="";
    if (n==3 && !strncasecmp(s,"day",3)) range="day";
    if (n==5 && !strncasecmp(s,"month",5)) range="month";
    if (n==4 && !strncasecmp(s,"year",4)) range="year";
    if (!vr_json_object_set_string(out,"rag_search_time_range",range,strlen(range),e)) return false;
    int64_t v=0;
    (void)vr_json_value_i64(d,field(d,r,"rag_search_safesearch"),&v);
    if (!vr_json_object_set_i64(out,"rag_search_safesearch",v<0?0:v>2?2:v,e)) return false;
    v=1;
    (void)vr_json_value_i64(d,field(d,r,"rag_search_pageno"),&v);
    if (!vr_json_object_set_i64(out,"rag_search_pageno",v<1?1:v>100?100:v,e)) return false;
    vr_json_value embed=field(d,r,"rag_embedding_openai");
    (void)str(d,field(d,embed,"api_key_enc"),"",&n);
    if (!vr_json_object_set_bool(out,"rag_embedding_api_key_set",n!=0,e)) return false;
    s=str(d,field(d,embed,"base_url"),"https://api.openai.com/v1",&n);
    if (!normalized_url(out,s,n,e)) return false;
    vr_json_value timeout=field(d,embed,"timeout_seconds");double timeout_n;
    if (!present(d,timeout)) timeout=field(d,r,"rag_embedding_timeout_seconds");
    return !vr_json_value_number(d,timeout,&timeout_n) || timeout_n==0.0 ||
        (typed_real?real_value(out,"rag_embedding_timeout_seconds",timeout_n,e):copy(out,"rag_embedding_timeout_seconds",d,timeout,e));
}
static bool selected_view(vr_json_document *out,const vr_json_document *profile,
                          const vr_json_document *cat,vr_error *e) {
    vr_json_value root=vr_json_root_value(profile);
    size_t pn,mn;
    const char *p=str(profile,field(profile,root,"translate_model_provider_id"),"",&pn);
    const char *m=str(profile,field(profile,root,"translate_model_id"),"",&mn);
    trim(&p,&pn);trim(&m,&mn);
    if (!pn || !mn || (pn==6 && !memcmp(p,"legacy",6))) return true;
    vr_json_value rows=field(cat,vr_json_root_value(cat),"providers");
    if (!vr_json_value_is_array(cat,rows)) return true;
    for (size_t i=0;i<vr_json_value_size(cat,rows);i++) {
        vr_json_value provider=vr_json_array_get_value(cat,rows,i);
        if (!equals(cat,field(cat,provider,"id"),p,pn)) continue;
        vr_json_value models=field(cat,provider,"models");
        if (!vr_json_value_is_array(cat,models)) return true;
        for (size_t j=0;j<vr_json_value_size(cat,models);j++) {
            vr_json_value model=vr_json_array_get_value(cat,models,j);
            if (!equals(cat,field(cat,model,"id"),m,mn)) continue;
            size_t key_n;
            (void)str(cat,field(cat,provider,"api_key_enc"),"",&key_n);
            return vr_json_object_set_bool(out,"openai_api_key_set",key_n!=0,e) &&
                copy(out,"openai_base_url",cat,field(cat,provider,"base_url"),e) &&
                vr_json_object_set_string(out,"openai_model",m,mn,e) &&
                copy(out,"openai_temperature",cat,field(cat,model,"temperature"),e) &&
                copy(out,"openai_timeout_seconds",cat,field(cat,provider,"timeout_seconds"),e) &&
                copy(out,"openai_max_retries",cat,field(cat,provider,"max_retries"),e) &&
                copy(out,"openai_api_type",cat,field(cat,provider,"api_type"),e) &&
                copy(out,"openai_enable_thinking",cat,field(cat,model,"enable_thinking"),e) &&
                copy(out,"cerebras_reasoning_effort",cat,field(cat,model,"reasoning_effort"),e) &&
                copy(out,"cerebras_reasoning_format",cat,field(cat,model,"reasoning_format"),e);
        }
        break;
    }
    return true;
}
/* Local embedding diagnostics use the base view, not selected provider
 * readback (which would unnecessarily touch catalog or reject oversized
 * catalogs). Preserve exactly the shared default/fallback rules. */
bool vr_subtitle_translate_base_view_json(const char *raw,size_t length,char **response,vr_error *e) {
    vr_json_document *in=NULL,*out=NULL;
    *response=NULL;size_t n;
    bool okay=vr_json_parse(raw,length,SETTINGS_MAX,&in,e) &&
        load_defaults(&out,e) &&
        base_view(out,in,false,e) && vr_json_write(out,response,&n,e);
    vr_json_document_free(in);vr_json_document_free(out);return okay;
}
int vr_subtitle_translate_settings_read(vr_db_pool *db,char **response,const char **detail,vr_error *e) {
    vr_db_result *res=NULL;
    vr_json_document *in[3]={NULL},*out=NULL;
    *response=NULL; *detail="internal server error";
    int code=500;
    /* Rust read/selected_view deserializes all three complete Values, even
     * if no selection matches and the offending field is never projected.
     * Preserve the existing single-statement snapshot and per-row byte
     * bound. Qualify every Value before the catalog size/business check.
     * Text materialization below is not a hard PostgreSQL memory limit. */
    static const char query[]=
        "WITH stored AS (SELECT requested.ord,COALESCE(a.value_json,'{}'::jsonb) AS value"
        " FROM (VALUES (0,'subtitle.translate'),(1,'subtitle.auto_profile'),"
        " (2,'subtitle.model_providers')) AS requested(ord,key)"
        " LEFT JOIN app_settings a ON a.key=requested.key)"
        " SELECT CASE WHEN octet_length(value::text)>4194304 THEN NULL"
        " WHEN jsonb_path_exists(value,'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')"
        " OR jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ >= 1e309 || @ <= -1e309))') THEN NULL"
        " WHEN jsonb_path_exists(value,'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN NULL"
        " ELSE value::text END FROM stored ORDER BY ord";
    if (!vr_db_query_params(db,query,0,NULL,&res,e)) return 500;
    for (size_t i=0;i<3;i++) {
        size_t n; const char *s=vr_db_result_value(res,i,0,&n);
        if (!s) {
            vr_error_set(e,VR_ERROR_INTERNAL,"subtitle translation settings value exceeds qualified bounds");
            goto done;
        }
        if (!vr_json_parse(s,n,SETTINGS_MAX,&in[i],e)) goto done;
    }
    vr_json_value rows=field(in[2],vr_json_root_value(in[2]),"providers");
    if (vr_json_value_is_array(in[2],rows) && vr_json_value_size(in[2],rows)>200) {
        code=400; *detail="invalid input: provider catalog exceeds configured limit";goto done;
    }
    size_t n;
    if (load_defaults(&out,e) &&
        get_real_defaults(out,e) && base_view(out,in[0],true,e) && selected_view(out,in[1],in[2],e) &&
        vr_json_write(out,response,&n,e)) code=200;
done:
    vr_db_result_free(res);
    for (size_t i=0;i<3;i++) vr_json_document_free(in[i]);
    vr_json_document_free(out);
    return code;
}

/* PUT is deliberately independent of network/model execution. The original
 * serde Value patch accepts last duplicate keys and iterates lexically. */
typedef struct {const char *key;int64_t low,high;} integer_bound;
typedef struct {const char *key;double low,high;} number_bound;
static const integer_bound int_bounds[]={
    {"index_max_tokens",128,16384},{"index_batch_size",1,30},{"index_context_chars",4000,100000},
    {"default_batch_size",1,50},{"default_parallelism",1,8},{"default_max_retries",0,10},
    {"rag_top_k",0,30},{"rag_dictionary_top_k",0,30},{"rag_embedding_dimensions",1,4096},
    {"rag_agent_parallelism",1,8},{"rag_search_pageno",1,100},{"rag_search_safesearch",0,2}};
static const number_bound float_bounds[]={
    {"index_temperature",0,2},{"index_timeout_seconds",15,300},{"rag_min_score",0,1},
    {"rag_dictionary_min_quality",0,1},{"rag_embedding_timeout_seconds",1,600},{"rag_agent_timeout_seconds",10,900}};
static bool eqkey(yyjson_val *k,const char *s){
    return yyjson_get_len(k)==strlen(s)&&!memcmp(yyjson_get_str(k),s,strlen(s));
}
static bool retired(const char *k,size_t n){
    return (n==6&&!memcmp(k,"openai",6))||(n>=7&&!memcmp(k,"openai_",7))||(n>=9&&!memcmp(k,"cerebras_",9));
}
static bool mput(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *k,yyjson_mut_val *v){
    yyjson_mut_val *key=yyjson_mut_strcpy(d,k);
    return key&&v&&yyjson_mut_obj_put(obj,key,v);
}
static bool mstring(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *k,const char *s,size_t n){
    return mput(d,obj,k,yyjson_mut_strncpy(d,s,n));
}
static bool patch_error(const char **detail,const char *value){*detail=value;return false;}
static bool bounds_valid(yyjson_val *key,yyjson_val *value,const char **detail){
    const char *const flags[]={"default_auto_shrink","default_auto_recover","default_merge_short_scenes",
        "default_share_memory","default_resume_checkpoints","default_enable_summary"};
    for(size_t i=0;i<sizeof(flags)/sizeof(*flags);i++)
        if(eqkey(key,flags[i])&&!yyjson_is_bool(value))return patch_error(detail,"invalid input: translation settings requires boolean");
    for(size_t i=0;i<sizeof(int_bounds)/sizeof(*int_bounds);i++)if(eqkey(key,int_bounds[i].key)){
        if(!yyjson_is_sint(value)&&!(yyjson_is_uint(value)&&yyjson_get_uint(value)<=INT64_MAX))
            return patch_error(detail,"invalid input: translation settings requires integer");
        int64_t x=yyjson_get_sint(value);
        if(x<int_bounds[i].low||x>int_bounds[i].high)return patch_error(detail,"invalid input: translation integer out of range");
    }
    for(size_t i=0;i<sizeof(float_bounds)/sizeof(*float_bounds);i++)if(eqkey(key,float_bounds[i].key)){
        if(!yyjson_is_num(value))return patch_error(detail,"invalid input: translation settings requires number");
        double x=yyjson_get_num(value);
        if(!isfinite(x)||x<float_bounds[i].low||x>float_bounds[i].high)
            return patch_error(detail,"invalid input: translation number out of range");
    }
    return true;
}
static bool valid_summary(const char *s,size_t n){
    if(n>1024)return false;
    int32_t i=0;while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0||u_charType(cp)==U_CONTROL_CHAR)return false;}
    return true;
}
static bool copy_normalized(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,const char *s,size_t n,
                             bool url,const char *fallback,vr_error *e){
    vr_json_document *tmp=NULL;char *raw=NULL;size_t bytes=0;
    if(!vr_json_parse("{}",2,SETTINGS_MAX,&tmp,e))return false;
    const char *fieldname=url?"rag_embedding_base_url":key;
    bool ok=(url?normalized_url(tmp,s,n,e):csv(tmp,key,s,n,fallback,e))&&vr_json_write(tmp,&raw,&bytes,e);
    yyjson_doc *parsed=ok?yyjson_read(raw,bytes,0):NULL;
    if(ok&&!parsed)ok=false;
    if(ok){
        yyjson_val *value=yyjson_obj_get(yyjson_doc_get_root(parsed),fieldname);
        const char *v=yyjson_get_str(value);size_t length=yyjson_get_len(value);
        if(!v){v=url?"https://api.openai.com/v1":"";length=strlen(v);}
        ok=mstring(d,obj,key,v,length);
    }
    free(raw);yyjson_doc_free(parsed);vr_json_document_free(tmp);return ok;
}
static const char *mstr(yyjson_mut_val *obj,const char *key,const char *fallback,size_t *len){
    yyjson_mut_val *v=yyjson_mut_obj_get(obj,key);
    const char *s=yyjson_mut_get_str(v);*len=s?yyjson_mut_get_len(v):strlen(fallback);return s?s:fallback;
}
static bool match_text(const char *s,size_t n,const char *text){return n==strlen(text)&&!memcmp(s,text,n);}
static yyjson_doc *canonical_body(const char *body,size_t len,vr_error *e){
    vr_json_document *in=NULL;char *raw=NULL;size_t bytes=0;yyjson_doc *d=NULL;
    if(vr_json_parse(body,len,SETTINGS_MAX,&in,e)&&vr_json_write_canonical(in,SETTINGS_MAX,&raw,&bytes,e))d=yyjson_read(raw,bytes,0);
    vr_json_document_free(in);vr_secret_compat_free(raw,bytes);return d;
}
static bool normalize_patch(yyjson_mut_doc *d,yyjson_mut_val *obj,yyjson_val *defaults_root,vr_error *e,const char **detail){
    size_t n=0;const char *s=mstr(obj,"default_provider","",&n);
    if(yyjson_mut_is_str(yyjson_mut_obj_get(obj,"default_provider"))&&
       !match_text(s,n,"openai")&&!match_text(s,n,"index_translate")&&!match_text(s,n,"mock")&&!match_text(s,n,"noop"))
        return patch_error(detail,"invalid input: unsupported default translation provider");
    const char *const limited[]={"index_domain","index_glossary","index_instruction"};
    const int limits[]={90,4000,2000};
    for(size_t i=0;i<3;i++){
        yyjson_mut_val *v=yyjson_mut_obj_get(obj,limited[i]);if(!yyjson_mut_is_str(v))continue;
        s=yyjson_mut_get_str(v);n=yyjson_mut_get_len(v);
        if(!mstring(d,obj,limited[i],s,char_limit(s,n,limits[i])))return false;
    }
    const integer_bound integers[]={{"default_batch_size",1,50},{"default_parallelism",1,8},{"default_max_retries",0,10},
       {"rag_top_k",0,30},{"rag_embedding_dimensions",1,4096},{"rag_dictionary_top_k",0,30},
       {"rag_agent_parallelism",1,8},{"rag_search_safesearch",0,2},{"rag_search_pageno",1,100}};
    for(size_t i=0;i<sizeof(integers)/sizeof(*integers);i++){
        const integer_bound *b=&integers[i];yyjson_mut_val *v=yyjson_mut_obj_get(obj,b->key);int64_t x=0;
        if(yyjson_mut_is_sint(v)||(yyjson_mut_is_uint(v)&&yyjson_mut_get_uint(v)<=INT64_MAX))x=yyjson_mut_get_sint(v);
        if(!x)x=yyjson_get_sint(yyjson_obj_get(defaults_root,b->key));
        if(x<b->low)x=b->low;
        if(x>b->high)x=b->high;
        if(!mput(d,obj,b->key,yyjson_mut_sint(d,x)))return false;
    }
    const number_bound numbers[]={{"rag_min_score",0,1},{"rag_dictionary_min_quality",0,1},
                                 {"rag_agent_timeout_seconds",10,900},{"rag_embedding_timeout_seconds",1,600}};
    for(size_t i=0;i<sizeof(numbers)/sizeof(*numbers);i++){
        const number_bound *b=&numbers[i];yyjson_mut_val *v=yyjson_mut_obj_get(obj,b->key);
        double x=yyjson_mut_is_num(v)?yyjson_mut_get_num(v):yyjson_get_num(yyjson_obj_get(defaults_root,b->key));
        if(!x&&i!=1)x=yyjson_get_num(yyjson_obj_get(defaults_root,b->key));
        if(x<b->low)x=b->low;
        if(x>b->high)x=b->high;
        if(!mput(d,obj,b->key,yyjson_mut_real(d,x)))return false;
    }
    s=mstr(obj,"rag_embedding_provider","openai",&n);trim(&s,&n);
    const char *provider=n==5&&!strncasecmp(s,"local",5)?"local":"openai";
    if(!mstring(d,obj,"rag_embedding_provider",provider,strlen(provider)))return false;
    const char *const trimmed[]={"rag_embedding_model","rag_embedding_model_dir","rag_embedding_device","rag_search_url","rag_search_language","rag_search_time_range","rag_domain"};
    for(size_t i=0;i<sizeof(trimmed)/sizeof(*trimmed);i++){
        yyjson_mut_val *v=yyjson_mut_obj_get(obj,trimmed[i]);if(!yyjson_mut_is_str(v))continue;
        s=yyjson_mut_get_str(v);n=yyjson_mut_get_len(v);trim(&s,&n);
        if(!mstring(d,obj,trimmed[i],s,n))return false;
    }
    const char *const csv_names[]={"rag_search_categories","rag_search_engines","rag_search_fallback_engines"};
    const char *const csv_defaults[]={"general","","bing,baidu"};
    for(size_t i=0;i<3;i++){
        s=mstr(obj,csv_names[i],"",&n);
        if(memchr(s,0,n))return patch_error(detail,"internal server error");
        if(!copy_normalized(d,obj,csv_names[i],s,n,false,csv_defaults[i],e))return false;
    }
    s=mstr(obj,"rag_search_language","all",&n);if(!n){s="all";n=3;}trim(&s,&n);
    if(!mstring(d,obj,"rag_search_language",s,char_limit(s,n,32)))return false;
    s=mstr(obj,"rag_search_time_range","",&n);trim(&s,&n);
    const char *range=n==3&&!strncasecmp(s,"day",3)?"day":n==5&&!strncasecmp(s,"month",5)?"month":n==4&&!strncasecmp(s,"year",4)?"year":"";
    return mstring(d,obj,"rag_search_time_range",range,strlen(range));
}
static bool patch_translate(yyjson_mut_doc *d,yyjson_val *body,yyjson_val *baseline,vr_error *e,const char **detail){
    yyjson_mut_val *obj=yyjson_mut_doc_get_root(d);
    yyjson_mut_val *embed=yyjson_mut_obj_get(obj,"rag_embedding_openai");
    if(!yyjson_mut_is_obj(embed))embed=yyjson_mut_obj(d);
    else embed=yyjson_mut_val_mut_copy(d,embed);
    if(!embed)return false;
    size_t i,n;yyjson_val *key,*value;
    yyjson_obj_foreach(body,i,n,key,value){
        if(yyjson_is_null(value))continue;
        const char *k=yyjson_get_str(key);size_t kn=yyjson_get_len(key);
        if(!bounds_valid(key,value,detail))return false;
        if(eqkey(key,"summary_model_provider_id")||eqkey(key,"summary_model_id")){
            const char *s=yyjson_get_str(value);size_t len=yyjson_get_len(value);
            if(!s||!valid_summary(s,len))return patch_error(detail,"invalid input: invalid summary model identifier");
            trim(&s,&len);if(!mstring(d,obj,k,s,len))return false;
        }else if(eqkey(key,"rag_embedding_api_key")){
            const char *s=yyjson_get_str(value);size_t len=yyjson_get_len(value);
            if(!s)return patch_error(detail,"invalid input: API key must be string");
            trim(&s,&len);
            if(!len)yyjson_mut_obj_remove_key(embed,"api_key_enc");
            else{
                if(memchr(s,0,len))return patch_error(detail,"internal server error");
                size_t pn=sizeof("dbplain:v1:")-1U;char *raw=malloc(pn+len+1U);if(!raw)return false;
                memcpy(raw,"dbplain:v1:",pn);memcpy(raw+pn,s,len);raw[pn+len]=0;
                bool ok=mstring(d,embed,"api_key_enc",raw,pn+len);vr_secret_compat_free(raw,pn+len);
                if(!ok)return false;
            }
        }else if(retired(k,kn))return patch_error(detail,"invalid input: retired model connection settings; use model services");
        else if(eqkey(key,"rag_embedding_base_url")){
            const char *s=yyjson_get_str(value);size_t len=yyjson_get_len(value);
            if(!s)return patch_error(detail,"invalid input: embedding URL must be string");
            if(memchr(s,0,len))return patch_error(detail,"internal server error");
            /* Reuse the read projection's native normalization, with the
             * explicit write fallback used by Rust for an empty URL. */
            if(!copy_normalized(d,embed,"base_url",s,len,true,"",e))return false;
        }else if(eqkey(key,"rag_embedding_timeout_seconds")){
            if(!mput(d,embed,"timeout_seconds",yyjson_val_mut_copy(d,value))||!mput(d,obj,k,yyjson_val_mut_copy(d,value)))return false;
        }else if(eqkey(key,"rag_embedding_api_key_set"))continue;
        else if(yyjson_obj_getn(baseline,k,kn)){
            if(!mput(d,obj,k,yyjson_val_mut_copy(d,value)))return false;
        }
    }
    if(!mput(d,obj,"rag_embedding_openai",embed))return false;
    yyjson_mut_obj_iter iter=yyjson_mut_obj_iter_with(obj);yyjson_mut_val *mk;
    while((mk=yyjson_mut_obj_iter_next(&iter)))if(retired(yyjson_mut_get_str(mk),yyjson_mut_get_len(mk)))
        (void)yyjson_mut_obj_iter_remove(&iter);
    return normalize_patch(d,obj,baseline,e,detail);
}
static const char *provider_error(vr_error *e){
    /* Render static safe messages only, never provider values/credentials. */
    static const char *const messages[]={
        "selected translation provider was removed","selected translation model was removed","select a model in the global model service settings",
        "provider catalog exceeds configured limit","translation provider base_url absent","unsupported translation provider API type",
        "model maximum output must fit into context","invalid stored translation token","translation base URL invalid","translation base URL requires HTTPS or loopback",
        "unsupported stored secret ciphertext","invalid stored reasoning effort"};
    static _Thread_local char detail[256];
    if(e->code==VR_ERROR_UNAVAILABLE)return "upstream temporarily unavailable";
    if(e->code!=VR_ERROR_INVALID_ARGUMENT&&e->code!=VR_ERROR_NOT_FOUND)return "internal server error";
    for(size_t i=0;i<sizeof(messages)/sizeof(*messages);i++)if(!strcmp(e->message,messages[i])){
        const char *prefix=e->code==VR_ERROR_NOT_FOUND?"resource not found: ":"invalid input: ";
        snprintf(detail,sizeof(detail),"%s%s",prefix,messages[i]);return detail;
    }
    /* secret_compat's fixed messages contain no key material. */
    snprintf(detail,sizeof(detail),"%s%s","invalid input: ","summary model selection unavailable");
    return detail;
}
int vr_subtitle_translate_settings_write(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *e){
    *response=NULL;*detail=NULL;int code=500;
    yyjson_doc *input=canonical_body(body,length,e),*baseline=NULL,*original=NULL,*profile=NULL,*catalog=NULL;
    yyjson_mut_doc *stored=NULL;vr_db_transaction *tx=NULL;vr_db_result *res=NULL;
    vr_json_document *view_inputs[3]={NULL},*out=NULL;char *buffer=NULL;size_t bytes=0;
    if(!input){code=400;*detail="invalid JSON body";goto done;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true"))){code=409;*detail="conflict: V1 translation settings writes disabled";goto done;}
    if(!yyjson_is_obj(yyjson_doc_get_root(input))){code=400;*detail="invalid input: translation settings requires object";goto done;}
    if(yyjson_obj_size(yyjson_doc_get_root(input))>2048){code=400;*detail="invalid input: translation settings too many fields";goto done;}
    baseline=yyjson_read(defaults,strlen(defaults),0);if(!baseline)goto done;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !vr_db_transaction_query(tx,"SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='subtitle.translate' FOR UPDATE",0,NULL,&res,e))goto done;
    if(vr_db_result_rows(res)){
        size_t n;const char *s=vr_db_result_value(res,0,0,&n);if(!s||n>SETTINGS_MAX)goto done;
        original=yyjson_read(s,n,0);if(!original)goto done;
    }
    vr_db_result_free(res);res=NULL;
    if(original&&yyjson_is_obj(yyjson_doc_get_root(original)))stored=yyjson_doc_mut_copy(original,NULL);
    else {stored=yyjson_mut_doc_new(NULL);if(stored)yyjson_mut_doc_set_root(stored,yyjson_mut_obj(stored));}
    if(!stored||!yyjson_mut_doc_get_root(stored))goto done;
    if(!patch_translate(stored,yyjson_doc_get_root(input),yyjson_doc_get_root(baseline),e,detail)){
        if(*detail&&strcmp(*detail,"internal server error"))code=400;
        goto done;
    }
    yyjson_mut_val *obj=yyjson_mut_doc_get_root(stored);size_t pn,mn;
    const char *p=mstr(obj,"summary_model_provider_id","",&pn),*m=mstr(obj,"summary_model_id","",&mn);
    if(pn||mn){
        if(!pn||!mn||match_text(p,pn,"legacy")||match_text(p,pn,"index_translate")||memchr(p,0,pn)||memchr(m,0,mn)){
            code=400;*detail="invalid input: select both summary provider and model, or inherit the translation model";goto done;
        }
        if(!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}')::text,"
            "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}')::text",0,NULL,&res,e))goto done;
        size_t a,b;const char *x=vr_db_result_value(res,0,0,&a),*y=vr_db_result_value(res,0,1,&b);
        if(!x||!y||a>SETTINGS_MAX||b>SETTINGS_MAX)goto done;
        profile=yyjson_read(x,a,0);catalog=yyjson_read(y,b,0);if(!profile||!catalog)goto done;
        vr_model_provider resolved={0};bool valid=vr_model_provider_resolve(yyjson_doc_get_root(profile),yyjson_doc_get_root(catalog),p,m,&resolved,e);
        vr_model_provider_clear(&resolved);
        vr_db_result_free(res);res=NULL;
        if(!valid){code=e->code==VR_ERROR_NOT_FOUND?404:e->code==VR_ERROR_UNAVAILABLE?502:e->code==VR_ERROR_INVALID_ARGUMENT?400:500;*detail=provider_error(e);goto done;}
    }
    buffer=yyjson_mut_write(stored,0,&bytes);if(!buffer||bytes>SETTINGS_MAX)goto done;
    if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate',$1::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",1,(const char *const[]){buffer},&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    /* Original selected_view runs after commit and returns the state this
     * request stored, not a subsequent writer's state. */
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(!committed)goto done;
    if(!vr_json_parse(buffer,bytes,SETTINGS_MAX,&view_inputs[0],e)||
       !vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}')::text,"
        "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}')::text",0,NULL,&res,e))goto done;
    for(size_t i=1;i<3;i++){
        size_t n;const char *s=vr_db_result_value(res,0,i-1U,&n);if(!s||!vr_json_parse(s,n,SETTINGS_MAX,&view_inputs[i],e))goto done;
    }
    vr_json_value rows=field(view_inputs[2],vr_json_root_value(view_inputs[2]),"providers");
    if(vr_json_value_is_array(view_inputs[2],rows)&&vr_json_value_size(view_inputs[2],rows)>200){
        code=400;*detail="invalid input: provider catalog exceeds configured limit";goto done;
    }
    size_t n;
    if(load_defaults(&out,e)&&base_view(out,view_inputs[0],false,e)&&
       selected_view(out,view_inputs[1],view_inputs[2],e)&&vr_json_write(out,response,&n,e))code=200;
done:
    vr_db_result_free(res);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(input);yyjson_doc_free(baseline);yyjson_doc_free(original);yyjson_doc_free(profile);yyjson_doc_free(catalog);
    yyjson_mut_doc_free(stored);vr_secret_compat_free(buffer,bytes);
    for(size_t i=0;i<3;i++)vr_json_document_free(view_inputs[i]);
    vr_json_document_free(out);
    if(!*detail)*detail="internal server error";
    if(code!=200){free(*response);*response=NULL;}return code;
}
