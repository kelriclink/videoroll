#include "videoroll/subtitle_translate_settings.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>

#define SETTINGS_MAX (4U*1024U*1024U)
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
    "\"rag_embedding_model_dir\":\"/models/embeddings\","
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
static bool base_view(vr_json_document *out,const vr_json_document *d,vr_error *e) {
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
        if (vr_json_value_number(d,v,&n) && n!=0.0 && !copy(out,nums[i],d,v,e)) return false;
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
    return !vr_json_value_number(d,timeout,&timeout_n) || timeout_n==0.0 || copy(out,"rag_embedding_timeout_seconds",d,timeout,e);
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
        vr_json_parse(defaults,strlen(defaults),SETTINGS_MAX,&out,e) &&
        base_view(out,in,e) && vr_json_write(out,response,&n,e);
    vr_json_document_free(in);vr_json_document_free(out);return okay;
}
int vr_subtitle_translate_settings_read(vr_db_pool *db,char **response,const char **detail,vr_error *e) {
    vr_db_result *res=NULL;
    vr_json_document *in[3]={NULL},*out=NULL;
    *response=NULL; *detail="internal server error";
    int code=500;
    if (!vr_db_query_params(db,
        "SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'{}')::text,"
        "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}')::text,"
        "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}')::text",
        0,NULL,&res,e)) return 500;
    for (size_t i=0;i<3;i++) {
        size_t n; const char *s=vr_db_result_value(res,0,i,&n);
        if (!s || !vr_json_parse(s,n,SETTINGS_MAX,&in[i],e)) goto done;
    }
    vr_json_value rows=field(in[2],vr_json_root_value(in[2]),"providers");
    if (vr_json_value_is_array(in[2],rows) && vr_json_value_size(in[2],rows)>200) {
        code=400; *detail="invalid input: provider catalog exceeds configured limit";goto done;
    }
    size_t n;
    if (vr_json_parse(defaults,strlen(defaults),SETTINGS_MAX,&out,e) &&
        base_view(out,in[0],e) && selected_view(out,in[1],in[2],e) &&
        vr_json_write(out,response,&n,e)) code=200;
done:
    vr_db_result_free(res);
    for (size_t i=0;i<3;i++) vr_json_document_free(in[i]);
    vr_json_document_free(out);
    return code;
}
