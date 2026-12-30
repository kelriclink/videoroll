#include "videoroll/translate_test.h"
#include "videoroll/translation_prompt.h"
#include "videoroll/management.h"
#include "videoroll/json.h"
#include <curl/curl.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define REQUEST_MAX (2U*1024U*1024U)
#define RESPONSE_MAX (256U*1024U)
static const char index_model[]="Index-Translate-35B-A3B";
static const char index_default_url[]="https://index-translate.bilibili.com/v1/chat/completions";
typedef struct {const char *s;size_t n;} text;
static text lit(const char *s){return (text){s,strlen(s)};}
static bool fail(vr_error *e,vr_error_code code,const char *message){vr_error_set(e,code,"%s",message);return false;}
static text get_text(yyjson_val *v,const char *fallback){
    const char *s=yyjson_get_str(v);return s?(text){s,yyjson_get_len(v)}:lit(fallback);
}
static bool same(text s,const char *v){return s.n==strlen(v)&&!memcmp(s.s,v,s.n);}
static bool trim(text *s){
    size_t at,n;
    if(!vr_management_trim_unicode_space(s->s,s->n,&at,&n))return false;
    s->s+=at;s->n=n;return true;
}
static bool valid_chars(text s,size_t max,bool controls){
    if(s.n>INT32_MAX)return false;
    int32_t at=0;size_t count=0;
    while(at<(int32_t)s.n){
        UChar32 cp;U8_NEXT((const uint8_t*)s.s,at,(int32_t)s.n,cp);
        if(cp<0||++count>max||(controls&&u_charType(cp)==U_CONTROL_CHAR))return false;
    }
    return true;
}
static char *copy_text(text s){
    char *v=malloc(s.n+1U);
    if(v){memcpy(v,s.s,s.n);v[s.n]=0;}return v;
}
void vr_translate_test_input_clear(vr_translate_test_input *i){
    if(!i)return;
    free(i->source);free(i->target);free(i->style);memset(i,0,sizeof(*i));
}
int vr_translate_test_parse(const char *body,size_t length,vr_translate_test_input *out,vr_error *e){
    memset(out,0,sizeof(*out));
    yyjson_doc *d=length<=REQUEST_MAX&&body?yyjson_read(body,length,0):NULL;
    if(!d){fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid JSON body");return 400;}
    yyjson_val *root=yyjson_doc_get_root(d),*key,*v;
    text parts[]={lit("Hello world."),lit("zh"),lit("口语自然")};
    const char *const keys[]={"text","target_lang","style"};
    bool seen[3]={0};size_t i,n;int code=422;
    if(yyjson_is_obj(root)){
        yyjson_obj_foreach(root,i,n,key,v){
            for(size_t j=0;j<3;j++)if(same(get_text(key,""),keys[j])){
                if(seen[j]||!yyjson_is_str(v))goto typed;
                seen[j]=true;parts[j]=get_text(v,"");break;
            }
        }
    }else if(yyjson_is_arr(root)){
        yyjson_arr_foreach(root,i,n,v){
            if(i>=3U){code=400;fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid JSON body");goto done;}
            if(!yyjson_is_str(v))goto typed;
            parts[i]=get_text(v,"");
        }
    }else goto typed;
    code=400;
    for(i=0;i<3;i++)if(!trim(&parts[i]))goto typed;
    if(!parts[0].n){fail(e,VR_ERROR_INVALID_ARGUMENT,"text is required");goto done;}
    if(!valid_chars(parts[0],2000,false)){fail(e,VR_ERROR_INVALID_ARGUMENT,"text too long (max 2000 chars)");goto done;}
    if(parts[1].n>80U||parts[2].n>200U||!valid_chars(parts[1],SIZE_MAX,true)||!valid_chars(parts[2],SIZE_MAX,true)){
        fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation test language or style");goto done;
    }
    if(!parts[1].n)parts[1]=lit("zh");
    if(!parts[2].n)parts[2]=lit("口语自然");
    out->source=copy_text(parts[0]);out->target=copy_text(parts[1]);out->style=copy_text(parts[2]);
    out->source_length=parts[0].n;out->target_length=parts[1].n;out->style_length=parts[2].n;
    if(!out->source||!out->target||!out->style){vr_translate_test_input_clear(out);fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate test input");code=500;goto done;}
    code=200;goto done;
typed:
    fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation test request fields");
done:yyjson_doc_free(d);return code;
}
void vr_translate_test_plan_clear(vr_translate_test_plan *p){
    if(!p)return;
    vr_model_provider_clear(&p->provider);yyjson_mut_doc_free(p->body);memset(p,0,sizeof(*p));
}
char *vr_index_translate_url(const char *raw,vr_error *e){
    if(!raw)raw=index_default_url;
    CURLU *url=curl_url();char *scheme=NULL,*host=NULL,*user=NULL,*password=NULL,*normalized=NULL,*out=NULL;
    if(!url){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to parse Index URL");return NULL;}
    if(curl_url_set(url,CURLUPART_URL,raw,CURLU_NON_SUPPORT_SCHEME)!=CURLUE_OK||
       curl_url_get(url,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK){fail(e,VR_ERROR_INVALID_ARGUMENT,"Index URL invalid");goto done;}
    (void)curl_url_get(url,CURLUPART_HOST,&host,0);(void)curl_url_get(url,CURLUPART_USER,&user,0);(void)curl_url_get(url,CURLUPART_PASSWORD,&password,0);
    bool official=host&&!strcasecmp(scheme,"https")&&!strcasecmp(host,"index-translate.bilibili.com");
    bool local=host&&!strcasecmp(scheme,"http")&&(!strcmp(host,"127.0.0.1")||!strcasecmp(host,"localhost"));
    if((!official&&!local)||(user&&*user)||password){fail(e,VR_ERROR_INVALID_ARGUMENT,"Index endpoint must be official HTTPS or local loopback");goto done;}
    if(curl_url_get(url,CURLUPART_URL,&normalized,CURLU_NO_DEFAULT_PORT)!=CURLUE_OK){fail(e,VR_ERROR_INVALID_ARGUMENT,"Index URL invalid");goto done;}
    out=copy_text(lit(normalized));if(!out)fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to copy Index URL");
done:curl_free(scheme);curl_free(host);curl_free(user);curl_free(password);curl_free(normalized);curl_url_cleanup(url);return out;
}
static uint64_t bounded(yyjson_val *v,uint64_t fallback,uint64_t min,uint64_t max){
    uint64_t n=yyjson_is_uint(v)?yyjson_get_uint(v):fallback;
    return n<min?min:n>max?max:n;
}
static bool add_message(yyjson_mut_doc *d,yyjson_mut_val *messages,const char *role,const text *parts,size_t count){
    size_t n=0;
    for(size_t i=0;i<count;i++){if(parts[i].n>RESPONSE_MAX-n)return false;n+=parts[i].n;}
    char *raw=malloc(n+1U);if(!raw)return false;
    size_t at=0;for(size_t i=0;i<count;i++){memcpy(raw+at,parts[i].s,parts[i].n);at+=parts[i].n;}raw[n]=0;
    yyjson_mut_val *obj=yyjson_mut_obj(d),*content=yyjson_mut_strncpy(d,raw,n);free(raw);
    return obj&&content&&yyjson_mut_obj_add_strcpy(d,obj,"role",role)&&yyjson_mut_obj_add_val(d,obj,"content",content)&&yyjson_mut_arr_append(messages,obj);
}
bool vr_translate_test_prepare(const vr_translate_test_input *in,yyjson_val *settings,yyjson_val *profile,
                               yyjson_val *catalog,const char *endpoint,vr_translate_test_plan *out,vr_error *e){
    memset(out,0,sizeof(*out));
    if(!in||!in->source||!in->target||!in->style||in->source_length>8000U||in->target_length>80U||in->style_length>200U)
        return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation test input");
    text mode=get_text(yyjson_obj_get(profile,"translate_provider"),"");
    if(!mode.n)mode=get_text(yyjson_obj_get(settings,"default_provider"),"openai");
    out->index_translate=same(mode,"index_translate");
    vr_model_provider *p=&out->provider;bool ok=false;
    if(same(mode,"openai")){
        /* Resolver uses same inherited provider/model fields as Rust; the
         * explicit profile values cannot broaden the URL allowlist. */
        if(!vr_model_provider_resolve(profile,catalog,"","",p,e))goto done;
        out->operation="subtitle_translate_test";
    }else if(out->index_translate){
        p->endpoint=vr_index_translate_url(endpoint?endpoint:index_default_url,e);if(!p->endpoint)goto done;
        p->model=copy_text(lit(index_model));p->api_type=copy_text(lit("index_translate"));
        if(!p->model||!p->api_type){fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate Index test plan");goto done;}
        p->max_output_tokens=bounded(yyjson_obj_get(settings,"index_max_tokens"),4096,128,8192);
        p->timeout_seconds=bounded(yyjson_obj_get(settings,"index_timeout_seconds"),120,15,300);
        yyjson_val *t=yyjson_obj_get(settings,"index_temperature");
        double temp=yyjson_is_num(t)?yyjson_get_num(t):0.0;p->temperature=temp<0?0:temp>2?2:temp;
        out->operation="index_translate_test";out->user_agent="Index-Translate-Client/1.0";
    }else{fail(e,VR_ERROR_UNAVAILABLE,"unsupported automatic translation test provider");goto done;}
    if(p->timeout_seconds>300)p->timeout_seconds=300;
    if(p->timeout_seconds<5)p->timeout_seconds=5;
    size_t style_n=0;const char *style=vr_translation_style_instruction(in->style,in->style_length,&style_n);
    text source={in->source,in->source_length},target={in->target,in->target_length},expanded={style,style_n};
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);out->body=d;
    yyjson_mut_val *body=d?yyjson_mut_obj(d):NULL,*messages=d?yyjson_mut_arr(d):NULL;
    if(!body||!messages||!yyjson_mut_obj_add_strcpy(d,body,"model",p->model)||
       !yyjson_mut_obj_add_real(d,body,"temperature",p->temperature)||!yyjson_mut_obj_add_val(d,body,"messages",messages))goto oom;
    yyjson_mut_doc_set_root(d,body);
    if(out->index_translate){
        yyjson_mut_val *kwargs=yyjson_mut_obj(d);
        text parts[]={lit("请将以下文本翻译为"),target,lit("，风格为"),expanded,lit("，只输出译文，不要解释。\n\n"),source};
        if(!kwargs||!yyjson_mut_obj_add_bool(d,kwargs,"enable_thinking",false)||
           !yyjson_mut_obj_add_val(d,body,"chat_template_kwargs",kwargs)||!yyjson_mut_obj_add_bool(d,body,"stream",false)||
           !yyjson_mut_obj_add_uint(d,body,"max_tokens",p->max_output_tokens)||
           !add_message(d,messages,"user",parts,sizeof(parts)/sizeof(*parts)))goto oom;
    }else{
        yyjson_mut_val *format=yyjson_mut_obj(d);
        if(!format||!yyjson_mut_obj_add_str(d,format,"type","json_object")||!yyjson_mut_obj_add_val(d,body,"response_format",format))goto oom;
        text system=lit("You are a professional translator. Return ONLY valid JSON.");
        text parts[]={lit("请翻译下面这段文本。\n要求：\n- 只输出 JSON 对象，不要输出解释；\n- 只翻译内容本身，不要补充；\n- 目标语言："),target,lit("\n- 风格："),expanded,
                      lit("\n\n输入文本：\n"),source,lit("\n\n输出 JSON：{\"translation\":\"\"}")};
        if(!add_message(d,messages,"system",&system,1)||!add_message(d,messages,"user",parts,sizeof(parts)/sizeof(*parts)))goto oom;
        if(p->enable_thinking){
            yyjson_mut_val *kwargs=yyjson_mut_obj(d);
            if(!kwargs||!yyjson_mut_obj_add_bool(d,kwargs,"enable_thinking",true)||!yyjson_mut_obj_add_val(d,body,"chat_template_kwargs",kwargs))goto oom;
        }
        if(p->max_output_tokens&&!yyjson_mut_obj_add_uint(d,body,"max_tokens",p->max_output_tokens<8192U?p->max_output_tokens:8192U))goto oom;
        if(!vr_model_provider_apply_openai_options(p,d,body,e))goto done;
    }
    ok=true;goto done;
oom:fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation test payload");
done:if(!ok)vr_translate_test_plan_clear(out);return ok;
}
/* serde_json::Value starts with remaining_depth=128 and refuses the
 * 128th nested container. Typed request ignored fields use Serde's
 * iterative IgnoredAny path instead and do not have this Value limit;
 * parse() never walks their contents. Check before copying any Value. */
static bool value_depth(yyjson_val *v,unsigned ancestors){
    if(!yyjson_is_arr(v)&&!yyjson_is_obj(v))return true;
    if(ancestors>=127U)return false;
    size_t i,n;yyjson_val *item,*key;
    if(yyjson_is_arr(v)){
        yyjson_arr_foreach(v,i,n,item)if(!value_depth(item,ancestors+1U))return false;
    }else{
        yyjson_obj_foreach(v,i,n,key,item)if(!value_depth(item,ancestors+1U))return false;
    }
    return true;
}
bool vr_translate_test_response(const vr_translate_test_input *in,bool index,yyjson_val *envelope,yyjson_mut_doc **out,vr_error *e){
    *out=NULL;
    if(!in||!in->source||in->source_length>8000U)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation test input");
    yyjson_val *first=yyjson_arr_get_first(yyjson_obj_get(envelope,"choices"));
    text raw=get_text(yyjson_obj_get(yyjson_obj_get(first,"message"),"content"),"");
    if(raw.n>RESPONSE_MAX||!trim(&raw)||!raw.n)return fail(e,VR_ERROR_UNAVAILABLE,"translation model returned empty content");
    text translated=raw;yyjson_doc *doc=NULL;bool ok=false;
    if(!index){
        doc=yyjson_read(raw.s,raw.n,0);
        if(!doc||!value_depth(yyjson_doc_get_root(doc),0U)){
            fail(e,VR_ERROR_UNAVAILABLE,"translation response is not JSON");goto done;
        }
        yyjson_val *root=yyjson_doc_get_root(doc),*v=NULL,*key,*item;size_t i,n;
        yyjson_obj_foreach(root,i,n,key,item)if(same(get_text(key,""),"translation"))v=item;
        translated=get_text(v,"");
        if(!trim(&translated)||!translated.n)translated=(text){in->source,in->source_length};
    }
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);yyjson_mut_val *obj=d?yyjson_mut_obj(d):NULL;
    if(!obj||!yyjson_mut_obj_add_val(d,obj,"translated_text",yyjson_mut_strncpy(d,translated.s,translated.n))){
        yyjson_mut_doc_free(d);fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation test response");goto done;
    }
    yyjson_mut_doc_set_root(d,obj);*out=d;ok=true;
done:yyjson_doc_free(doc);return ok;
}

/* Original settings::effective and providers::read_catalog decode every
 * JSONB Value, not only selected fields. Qualify that decode in PostgreSQL
 * before projecting any fields; arbitrary credential-bearing settings
 * never cross libpq. The 8 MiB root bound preserves the historical >2 MiB
 * valid scalar tests; near-f64 values are conservative holds, not a claim
 * that serde would reject them. */
#define TRANSLATE_VALUE_QUALIFICATION(v) \
    "CASE WHEN octet_length(" v "::text)>8388608 THEN 'bounded' " \
    "WHEN jsonb_path_exists(" v ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")') " \
    "OR jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 'invalid' " \
    "WHEN jsonb_path_exists(" v ",'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 'bounded' ELSE 'ok' END"

/* Deliberately read projections instead of entire app_settings/catalog JSON.
 * This partial handler must not obtain raw API key envelopes, decode legacy
 * secrets, resolve URLs, invoke transport, or write AI usage events. */
int vr_translate_test_admit(vr_db_pool *db,const char *body,size_t length,
                            const char **detail,bool *plain,vr_error *e,bool *ready){
    if(ready)*ready=false;
    *detail="internal server error";*plain=false;
    vr_translate_test_input input={0};
    int status=vr_translate_test_parse(body,length,&input,e);
    vr_translate_test_input_clear(&input);
    if(status!=200){
        if(status==400&&!strcmp(e->message,"text is required"))*detail="invalid input: text is required";
        else if(status==400&&!strcmp(e->message,"text too long (max 2000 chars)"))*detail="invalid input: text too long (max 2000 chars)";
        else if(status==400&&!strcmp(e->message,"invalid translation test language or style"))*detail="invalid input: invalid translation test language or style";
        else if(status==400){*plain=true;*detail="Failed to parse the request body as JSON";}
        else if(status==422){*plain=true;*detail="Failed to deserialize the JSON body into the target type";}
        return status;
    }
    int code=500;vr_db_result *res=NULL;yyjson_doc *profile=NULL,*settings=NULL,*meta=NULL;
    char *provider=NULL,*model=NULL;
    /* Bound every returned scalar in SQL, not only after libpq transfers.
     * Oversized provider/model identifiers are outside admitted configuration
     * limits: keep supported diagnostics at 501 rather than truncate IDs. */
    if(!vr_db_query_params(db,
        "WITH raw AS MATERIALIZED (SELECT "
        "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'{}'::jsonb) AS s,"
        "COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}'::jsonb) AS p),"
        "qualified AS MATERIALIZED (SELECT s,p," TRANSLATE_VALUE_QUALIFICATION("s") " AS s_state,"
        TRANSLATE_VALUE_QUALIFICATION("p") " AS p_state FROM raw)"
        " SELECT s_state,p_state,CASE WHEN s_state='ok' AND p_state='ok' THEN jsonb_build_object('translate_provider',"
        "CASE WHEN jsonb_typeof(p->'translate_provider')='string' THEN"
        " CASE WHEN octet_length(p->>'translate_provider')<=16 THEN p->>'translate_provider' ELSE '__unsupported__' END END,"
        "'translate_model_provider_id',CASE WHEN jsonb_typeof(p->'translate_model_provider_id')='string'"
        " AND octet_length(p->>'translate_model_provider_id')<=4096 THEN p->>'translate_model_provider_id' END,"
        "'translate_model_id',CASE WHEN jsonb_typeof(p->'translate_model_id')='string'"
        " AND octet_length(p->>'translate_model_id')<=4096 THEN p->>'translate_model_id' END,"
        "'selection_oversized',COALESCE((jsonb_typeof(p->'translate_model_provider_id')='string'"
        " AND octet_length(p->>'translate_model_provider_id')>4096) OR"
        " (jsonb_typeof(p->'translate_model_id')='string' AND octet_length(p->>'translate_model_id')>4096),false))::text END,"
        "CASE WHEN s_state='ok' AND p_state='ok' THEN jsonb_build_object('default_provider',CASE WHEN jsonb_typeof(s->'default_provider')='string' THEN"
        " CASE WHEN octet_length(s->>'default_provider')<=16 THEN s->>'default_provider' ELSE '__unsupported__' END END)::text END"
        " FROM qualified",0,NULL,&res,e))goto done;
    /* Original settings is read before profile, and only then mode. Any
     * known invalid Value is a database error; held valid-ish settings
     * do not proceed to model selection. */
    for(size_t column=0;column<2U;++column){
        const char *qualification=vr_db_result_value(res,0,column,NULL);
        if(!qualification)goto done;
        if(!strcmp(qualification,"bounded")){code=501;*detail="translation test model transport is not migrated yet";goto done;}
        if(strcmp(qualification,"ok"))goto done;
    }
    size_t pn,sn;const char *p=vr_db_result_value(res,0,2,&pn),*s=vr_db_result_value(res,0,3,&sn);
    if(!p||!s||pn>65536U||sn>256U)goto done;
    profile=yyjson_read(p,pn,0);settings=yyjson_read(s,sn,0);
    if(!profile||!settings)goto done;
    vr_db_result_free(res);res=NULL;
    yyjson_val *pro=yyjson_doc_get_root(profile);
    text mode=get_text(yyjson_obj_get(pro,"translate_provider"),"");
    if(!mode.n)mode=get_text(yyjson_obj_get(yyjson_doc_get_root(settings),"default_provider"),"openai");
    if(same(mode,"index_translate")){if(ready)*ready=true;code=501;*detail="translation test model transport is not migrated yet";goto done;}
    if(!same(mode,"openai")){code=502;*detail="upstream temporarily unavailable";goto done;}
    if(yyjson_get_bool(yyjson_obj_get(pro,"selection_oversized"))){code=501;*detail="translation test model transport is not migrated yet";goto done;}
    if(!vr_model_provider_select(pro,"","",&provider,&model,e)){
        if(e->code==VR_ERROR_INVALID_ARGUMENT){code=400;*detail="invalid input: select a model in the global model service settings";}
        goto done;
    }
    if(!strcmp(provider,"index_translate")){
        code=400;*detail="invalid input: Index-Translate must use its own API adapter, not an OpenAI provider";goto done;
    }
    /* First matching provider and model, in original order. A duplicate
     * later row cannot satisfy a missing model on the first row. No key,
     * base URL string or catalog item is returned across the DB boundary. */
    if(!vr_db_query_params(db,
        "WITH raw AS MATERIALIZED (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.model_providers'),'{}'::jsonb) AS root),"
        "qualified AS MATERIALIZED (SELECT root," TRANSLATE_VALUE_QUALIFICATION("root") " AS qualification FROM raw),"
        "rows AS MATERIALIZED (SELECT qualification,CASE WHEN qualification='ok' AND jsonb_typeof(root->'providers')='array' THEN root->'providers' ELSE '[]'::jsonb END AS v FROM qualified),"
        "p AS(SELECT item FROM rows CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_array_length(v)<=200 THEN v ELSE '[]'::jsonb END) WITH ORDINALITY AS a(item,ord)"
        " WHERE jsonb_array_length(v)<=200 AND jsonb_typeof(item->'id')='string' AND item->>'id'=$1 ORDER BY ord LIMIT 1),"
        "m AS(SELECT value AS item FROM p CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(item->'models')='array'"
        " THEN item->'models' ELSE '[]'::jsonb END) WITH ORDINALITY AS a(value,ord)"
        " WHERE jsonb_typeof(value->'id')='string' AND value->>'id'=$2 ORDER BY ord LIMIT 1),"
        "token_values AS(SELECT item->'context_window' AS ctx,item->'max_output_tokens' AS output FROM m),"
        "token_text AS(SELECT ctx,output,CASE WHEN jsonb_typeof(ctx)='string' THEN ltrim(ltrim(ctx#>>'{}','+'),'0') END AS ctx_digits,"
        " CASE WHEN jsonb_typeof(output)='string' THEN ltrim(ltrim(output#>>'{}','+'),'0') END AS output_digits FROM token_values)"
        " SELECT jsonb_build_object('qualification',rows.qualification,'count',jsonb_array_length(rows.v),'provider_found',EXISTS(SELECT 1 FROM p),"
        "'model_found',EXISTS(SELECT 1 FROM m),'base_url_present',COALESCE((SELECT jsonb_typeof(item->'base_url')='string' FROM p),false),"
        "'api_type_ok',COALESCE((SELECT CASE WHEN jsonb_typeof(item->'api_type')='string' THEN item->>'api_type' IN ('openai','cerebras') ELSE true END FROM p),false),"
        /* JSON-safe positive integer strings can have leading zeros. Filter
         * ASCII grammar in SQL, strip only the validated '+' and zeros, and
         * transfer <=16 digits; malformed nested values never leave DB. */
        "'context_window',(SELECT CASE jsonb_typeof(ctx) WHEN 'number' THEN CASE WHEN octet_length(ctx::text)<=16 THEN ctx END"
        " WHEN 'string' THEN CASE WHEN ctx#>>'{}' ~ '^[+]?[0-9]+$' AND length(ctx_digits) BETWEEN 1 AND 16 THEN to_jsonb(ctx_digits) END END FROM token_text),"
        "'max_output_tokens',(SELECT CASE jsonb_typeof(output) WHEN 'number' THEN CASE WHEN octet_length(output::text)<=16 THEN output END"
        " WHEN 'string' THEN CASE WHEN output#>>'{}' ~ '^[+]?[0-9]+$' AND length(output_digits) BETWEEN 1 AND 16 THEN to_jsonb(output_digits) END END FROM token_text))::text FROM rows",
        2,(const char *const[]){provider,model},&res,e))goto done;
    size_t n;const char *m=vr_db_result_value(res,0,0,&n);
    if(!m||n>1024U)goto done;
    meta=yyjson_read(m,n,0);if(!meta)goto done;
    yyjson_val *r=yyjson_doc_get_root(meta);
    const char *qualification=yyjson_get_str(yyjson_obj_get(r,"qualification"));
    if(!qualification)goto done;
    if(!strcmp(qualification,"bounded")){code=501;*detail="translation test model transport is not migrated yet";goto done;}
    if(strcmp(qualification,"ok"))goto done;
    if(yyjson_get_uint(yyjson_obj_get(r,"count"))>200U){code=400;*detail="invalid input: provider catalog exceeds configured limit";goto done;}
    if(!yyjson_get_bool(yyjson_obj_get(r,"provider_found"))){code=404;*detail="resource not found: selected translation provider was removed";goto done;}
    if(!yyjson_get_bool(yyjson_obj_get(r,"model_found"))){code=404;*detail="resource not found: selected translation model was removed";goto done;}
    if(!yyjson_get_bool(yyjson_obj_get(r,"base_url_present"))){code=400;*detail="invalid input: translation provider base_url absent";goto done;}
    if(!yyjson_get_bool(yyjson_obj_get(r,"api_type_ok"))){code=400;*detail="invalid input: unsupported translation provider API type";goto done;}
    uint64_t ctx=vr_model_provider_positive_token(yyjson_obj_get(r,"context_window"));
    uint64_t output=vr_model_provider_positive_token(yyjson_obj_get(r,"max_output_tokens"));
    if(ctx&&output&&output>=ctx){code=400;*detail="invalid input: model maximum output must fit into context";goto done;}
    if(ready)*ready=true;
    code=501;*detail="translation test model transport is not migrated yet";
done:
    vr_db_result_free(res);yyjson_doc_free(profile);yyjson_doc_free(settings);yyjson_doc_free(meta);free(provider);free(model);return code;
}

int vr_translate_test_validate(vr_db_pool *db,const char *body,size_t length,
                               const char **detail,bool *plain,vr_error *e){
    return vr_translate_test_admit(db,body,length,detail,plain,e,NULL);
}
