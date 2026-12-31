#include "videoroll/subtitle_providers.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include "videoroll/secret_compat.h"
#include <yyjson.h>
#include <curl/curl.h>
#include <unicode/utf8.h>
#include <math.h>
#include <strings.h>

#include <stdlib.h>
#include <string.h>

#define CATALOG_MAX (4U*1024U*1024U)
typedef struct { char *data; size_t len,capacity; } json_buffer;

static bool append(json_buffer *buffer,const char *value,size_t length) {
    if (length>=CATALOG_MAX || buffer->len>CATALOG_MAX-length-1) return false;
    size_t needed=buffer->len+length+1;
    if (needed>buffer->capacity) {
        size_t capacity=buffer->capacity?buffer->capacity:256;
        while (capacity<needed) capacity*=2;
        char *p=realloc(buffer->data,capacity);
        if (!p) return false;
        buffer->data=p; buffer->capacity=capacity;
    }
    memcpy(buffer->data+buffer->len,value,length);
    buffer->len+=length; buffer->data[buffer->len]='\0';
    return true;
}
static bool append_doc(json_buffer *buffer,vr_json_document *doc,vr_error *error) {
    char *value=NULL; size_t length=0;
    if (!vr_json_write(doc,&value,&length,error)) return false;
    bool okay=append(buffer,value,length);
    free(value);
    return okay;
}
static bool parse(const char *value,vr_json_document **out,vr_error *error) {
    return vr_json_parse(value,strlen(value),CATALOG_MAX,out,error);
}
static bool setting(vr_db_pool *db,const char *key,vr_json_document **doc,vr_error *error) {
    vr_db_result *result=NULL;
    if (!vr_db_query_params(db,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key=$1),'{}'::jsonb)::text",
                           1,&key,&result,error)) return false;
    size_t length=0;
    const char *value=vr_db_result_value(result,0,0,&length);
    bool okay=value && vr_json_parse(value,length,CATALOG_MAX,doc,error);
    vr_db_result_free(result);
    return okay;
}
static vr_json_value field(const vr_json_document *doc,vr_json_value obj,const char *key) {
    return vr_json_object_get_value(doc,obj,key);
}
static bool text_value(const vr_json_document *doc,vr_json_value obj,const char *key,
                       const char **text,size_t *length) {
    return vr_json_value_is_string(doc,field(doc,obj,key),text,length) && *length>0;
}
/* Default template carries the precise Rust fallback when the stored field
 * is absent, empty or of a wrong type. Only whitelisted public fields copy. */
static bool pick_text(vr_json_document *out,const char *key,const vr_json_document *in,
                      vr_json_value obj,const char *source,vr_error *error) {
    const char *text; size_t length;
    return !text_value(in,obj,source,&text,&length) ||
            vr_json_object_set_string(out,key,text,length,error);
}
static bool pick_int(vr_json_document *out,const char *key,const vr_json_document *in,
                     vr_json_value obj,const char *source,vr_error *error) {
    int64_t value;
    return !vr_json_value_i64(in,field(in,obj,source),&value) || !value ||
            vr_json_object_set_i64(out,key,value,error);
}
static bool pick_number(vr_json_document *out,const char *key,const vr_json_document *in,
                        vr_json_value obj,const char *source,bool nonzero,bool typed_real,vr_error *error) {
    vr_json_value value=field(in,obj,source);
    double number;
    if (!vr_json_value_number(in,value,&number) || (nonzero && number==0.0)) return true;
    if (!typed_real) return vr_json_object_copy_value(out,key,in,value,error);
    /* GET Rust uses as_f64/float_or even for stored integer Value. Convert
     * only the two built-in real fields, never custom opaque model values.
     * Extreme decimal parser behavior is not qualified across libraries. */
    if (!isfinite(number) || fabs(number)>1e308 ||
        (number!=0.0 && fabs(number)<1e-308)) {
        vr_error_set(error,VR_ERROR_INTERNAL,"builtin provider real projection unavailable");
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
    bool okay=raw && vr_json_parse(raw,length,CATALOG_MAX,&converted,error) &&
        vr_json_object_copy_value(out,key,converted,vr_json_root_value(converted),error);
    free(raw);yyjson_mut_doc_free(real);vr_json_document_free(converted);
    return okay;
}
static bool pick_bool(vr_json_document *out,const char *key,const vr_json_document *in,
                      vr_json_value obj,vr_error *error) {
    bool value;
    return !vr_json_value_is_bool(in,field(in,obj,key),&value) ||
            vr_json_object_set_bool(out,key,value,error);
}
static bool array_copy(vr_json_document *out,const char *key,const json_buffer *buffer,vr_error *error) {
    vr_json_document *doc=NULL;
    if (!vr_json_parse(buffer->data,buffer->len,CATALOG_MAX,&doc,error)) return false;
    bool okay=vr_json_object_copy_value(out,key,doc,vr_json_root_value(doc),error);
    vr_json_document_free(doc);
    return okay;
}
static bool builtin(const vr_json_document *in,json_buffer *catalog,bool typed_real,vr_error *error) {
    static const char provider[]=
        "{\"id\":\"index_translate\",\"name\":\"Index-Translate（官方免费）\","
        "\"base_url\":\"https://index-translate.bilibili.com/v1\",\"api_type\":\"index_translate\","
        "\"api_key_set\":false,\"models\":[],\"timeout_seconds\":120.0,\"max_retries\":2,"
        "\"kind\":\"builtin\",\"editable\":true,\"deletable\":false,\"supports_remote_catalog\":false,\"options\":{}}";
    static const char model[]=
        "{\"id\":\"Index-Translate-35B-A3B\",\"context_window\":null,\"max_output_tokens\":4096,"
        "\"temperature\":0.0,\"enable_thinking\":false,\"reasoning_effort\":\"medium\",\"reasoning_format\":\"hidden\"}";
    static const char options[]=
        "{\"batch_size\":12,\"context_chars\":6000,\"domain\":\"视频字幕\",\"glossary\":\"\",\"instruction\":\"\"}";
    vr_json_document *p=NULL,*m=NULL,*o=NULL;
    json_buffer models={0},options_json={0};
    vr_json_value obj=vr_json_root_value(in);
    bool okay=parse(provider,&p,error) && parse(model,&m,error) && parse(options,&o,error) &&
        pick_int(m,"max_output_tokens",in,obj,"index_max_tokens",error) &&
        pick_number(m,"temperature",in,obj,"index_temperature",false,typed_real,error) &&
        pick_number(p,"timeout_seconds",in,obj,"index_timeout_seconds",true,typed_real,error) &&
        pick_int(p,"max_retries",in,obj,"default_max_retries",error) &&
        pick_int(o,"batch_size",in,obj,"index_batch_size",error) &&
        pick_int(o,"context_chars",in,obj,"index_context_chars",error) &&
        pick_text(o,"domain",in,obj,"index_domain",error) &&
        pick_text(o,"glossary",in,obj,"index_glossary",error) &&
        pick_text(o,"instruction",in,obj,"index_instruction",error) &&
        append(&models,"[",1) && append_doc(&models,m,error) && append(&models,"]",1) &&
        array_copy(p,"models",&models,error) &&
        append_doc(&options_json,o,error) && array_copy(p,"options",&options_json,error) &&
        append_doc(catalog,p,error);
    free(models.data); free(options_json.data);
    vr_json_document_free(p); vr_json_document_free(m); vr_json_document_free(o);
    return okay;
}
static bool equals(const char *text,size_t length,const char *expected) {
    return strlen(expected)==length && memcmp(text,expected,length)==0;
}
static int public_model(const vr_json_document *in,vr_json_value row,json_buffer *out,
                        const char **detail,vr_error *error) {
    static const char defaults[]=
        "{\"id\":\"\",\"context_window\":null,\"max_output_tokens\":null,\"temperature\":0.2,"
        "\"enable_thinking\":false,\"reasoning_effort\":\"medium\",\"reasoning_format\":\"parsed\","
        "\"openai_reasoning_effort\":\"default\",\"fast_mode\":false,\"agent_stream\":true}";
    const char *id; size_t len,start,trimmed;
    if (!text_value(in,row,"id",&id,&len) ||
        !vr_management_trim_unicode_space(id,len,&start,&trimmed) || !trimmed || trimmed>256) {
        *detail="invalid input: invalid translation model ID"; return 400;
    }
    const char *limits[]={"context_window","max_output_tokens"};
    uint64_t values[2]={0,0};
    for (size_t i=0;i<2;++i) {
        vr_json_value value=field(in,row,limits[i]);
        if (!value || vr_json_value_is_null(in,value)) continue;
        if (!vr_json_value_u64(in,value,&values[i]) || values[i]<1 || values[i]>UINT64_C(9007199254740991)) {
            *detail="invalid input: invalid token limit"; return 400;
        }
    }
    if (values[0] && values[1]>=values[0]) {
        *detail="invalid input: output tokens must fit context"; return 400;
    }
    vr_json_value temp=field(in,row,"temperature");
    double number;
    if (vr_json_value_number(in,temp,&number) && (number<0.0 || number>2.0)) {
        *detail="invalid input: invalid model temperature"; return 400;
    }
    const char *mode; size_t mode_len;
    if ((text_value(in,row,"reasoning_effort",&mode,&mode_len) &&
         !equals(mode,mode_len,"low") && !equals(mode,mode_len,"medium") && !equals(mode,mode_len,"high")) ||
        (text_value(in,row,"reasoning_format",&mode,&mode_len) &&
         !equals(mode,mode_len,"parsed") && !equals(mode,mode_len,"raw") && !equals(mode,mode_len,"hidden"))) {
        *detail="invalid input: invalid model reasoning mode"; return 400;
    }
    vr_json_document *doc=NULL;
    bool okay=parse(defaults,&doc,error) &&
        vr_json_object_set_string(doc,"id",id+start,trimmed,error);
    for (size_t i=0;okay && i<2;++i) {
        if (values[i]) okay=vr_json_object_set_u64(doc,limits[i],values[i],error);
    }
    /* Rust's existing read catalog preserves a stored null/nonnumber
     * temperature, while validating numeric values. Match that projection. */
    if (okay && temp) okay=vr_json_object_copy_value(doc,"temperature",in,temp,error);
    okay=okay && pick_bool(doc,"enable_thinking",in,row,error) &&
        pick_text(doc,"reasoning_effort",in,row,"reasoning_effort",error) &&
        pick_text(doc,"reasoning_format",in,row,"reasoning_format",error) &&
        pick_text(doc,"openai_reasoning_effort",in,row,"openai_reasoning_effort",error) &&
        pick_bool(doc,"fast_mode",in,row,error) && pick_bool(doc,"agent_stream",in,row,error) &&
        append_doc(out,doc,error);
    vr_json_document_free(doc);
    return okay?200:500;
}
static int custom_provider(const vr_json_document *in,vr_json_value row,json_buffer *catalog,
                           const char **detail,vr_error *error) {
    static const char defaults[]=
        "{\"id\":\"\",\"name\":\"\",\"base_url\":\"\",\"api_type\":\"openai\",\"api_key_set\":false,"
        "\"models\":[],\"timeout_seconds\":180,\"max_retries\":3,\"kind\":\"custom\","
        "\"editable\":true,\"deletable\":true,\"supports_remote_catalog\":true,\"options\":{}}";
    const char *required[]={"id","name","base_url"};
    const char *messages[]={"invalid input: provider ID missing","invalid input: provider name missing",
                            "invalid input: provider URL missing"};
    const char *value[3]; size_t lengths[3];
    for (size_t i=0;i<3;++i) {
        if (!text_value(in,row,required[i],&value[i],&lengths[i])) {
            *detail=messages[i]; return 400;
        }
    }
    vr_json_value models=field(in,row,"models");
    if (models && !vr_json_value_is_array(in,models)) {
        *detail="invalid input: provider models must be an array"; return 400;
    }
    size_t count=models?vr_json_value_size(in,models):0;
    if (count>200) { *detail="invalid input: too many provider models"; return 400; }
    json_buffer array={0};
    vr_json_document *doc=NULL;
    int status=500;
    if (!append(&array,"[",1)) goto done;
    for (size_t i=0;i<count;++i) {
        if (i && !append(&array,",",1)) goto done;
        int rc=public_model(in,vr_json_array_get_value(in,models,i),&array,detail,error);
        if (rc!=200) { status=rc; goto done; }
    }
    const char *key; size_t key_length;
    bool configured=text_value(in,row,"api_key_enc",&key,&key_length);
    if (!append(&array,"]",1) || !parse(defaults,&doc,error)) goto done;
    for (size_t i=0;i<3;++i)
        if (!vr_json_object_set_string(doc,required[i],value[i],lengths[i],error)) goto done;
    if (!vr_json_object_set_bool(doc,"api_key_set",configured,error) ||
        !pick_text(doc,"api_type",in,row,"api_type",error) ||
        !pick_int(doc,"timeout_seconds",in,row,"timeout_seconds",error) ||
        !pick_int(doc,"max_retries",in,row,"max_retries",error) ||
        !array_copy(doc,"models",&array,error) || !append(catalog,",",1) ||
        !append_doc(catalog,doc,error)) goto done;
    status=200;
done:
    free(array.data); vr_json_document_free(doc);
    return status;
}

static int provider_catalog(vr_db_pool *db,char **response,
                            const char **detail,bool typed_real,vr_error *error) {
    vr_json_document *translate=NULL,*providers=NULL;
    json_buffer catalog={0};
    int status=500;
    *response=NULL; *detail="internal server error";
    if (!setting(db,"subtitle.translate",&translate,error) ||
        !setting(db,"subtitle.model_providers",&providers,error)) goto done;
    vr_json_value rows=field(providers,vr_json_root_value(providers),"providers");
    size_t count=vr_json_value_is_array(providers,rows)?vr_json_value_size(providers,rows):0;
    if (count>200) { *detail="invalid input: provider catalog exceeds configured limit"; status=400; goto done; }
    if (!append(&catalog,"[",1) || !builtin(translate,&catalog,typed_real,error)) goto done;
    for (size_t i=0;i<count;++i) {
        int rc=custom_provider(providers,vr_json_array_get_value(providers,rows,i),&catalog,detail,error);
        if (rc!=200) { status=rc; goto done; }
    }
    if (!append(&catalog,"]",1)) goto done;
    status=200;
    *response=catalog.data; catalog.data=NULL;
done:
    free(catalog.data); vr_json_document_free(translate); vr_json_document_free(providers);
    return status;
}

int vr_subtitle_provider_catalog(vr_db_pool *db,char **response,
                                const char **detail,vr_error *error) {
    return provider_catalog(db,response,detail,true,error);
}

/* Config only; normalize a synthetic/new configuration without connecting to
 * the provider. Existing catalog entries (including Fernet) are opaque. */
static bool contains_chars(const char *s,size_t n,size_t limit){
    if(!s||n>INT32_MAX)return false;
    int32_t i=0;size_t count=0;while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0||++count>limit)return false;}
    return true;
}
static bool trim_text(const char **s,size_t *n){
    size_t start=0,trimmed=0;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&trimmed))return false;
    *s+=start;*n=trimmed;return true;
}
static bool eqv(yyjson_val *v,const char *s){return yyjson_is_str(v)&&equals(yyjson_get_str(v),yyjson_get_len(v),s);}
static bool choice_text(const char *s,size_t n,const char *const *choices,size_t count){
    for(size_t i=0;i<count;i++)if(equals(s,n,choices[i]))return true;
    return false;
}
static const char *vtext(yyjson_val *obj,const char *key,const char *fallback,size_t *n){
    yyjson_val *v=yyjson_obj_get(obj,key);const char *s=yyjson_get_str(v);
    *n=s?yyjson_get_len(v):strlen(fallback);return s?s:fallback;
}
static bool invalid(const char **detail,const char *s){*detail=s;return false;}
static bool add_string(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,const char *s,size_t n){
    yyjson_mut_val *val=yyjson_mut_strncpy(d,s,n);return val&&yyjson_mut_obj_add_val(d,o,k,val);
}
static bool scalar_i64(yyjson_val *obj,const char *key,int64_t default_value,int64_t *out,const char **detail){
    yyjson_val *v=yyjson_obj_get(obj,key);
    if(!v){*out=default_value;return true;}
    if(!yyjson_is_sint(v)&&!(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX))
        return invalid(detail,"integer field invalid");
    *out=yyjson_get_sint(v);return true;
}
static bool budget(yyjson_val *obj,const char *key,uint64_t *out,const char **detail){
    yyjson_val *v=yyjson_obj_get(obj,key);*out=0;
    if(!v||yyjson_is_null(v))return true;
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)==0||yyjson_get_uint(v)>UINT64_C(9007199254740991))
        return invalid(detail,"token budget must be positive JSON-safe integer");
    *out=yyjson_get_uint(v);return true;
}
static bool normalize_url(const char *raw,size_t length,char **out,size_t *out_length,const char **detail){
    *out=NULL;*out_length=0;
    const char *s=raw;size_t n=length;
    if(!contains_chars(raw,length,2048)||!trim_text(&s,&n)||!n)return invalid(detail,"provider URL length invalid");
    if(memchr(s,0,n))return invalid(detail,"provider URL invalid");
    char *str=malloc(n+12U);if(!str)return false;
    memcpy(str,s,n);str[n]=0;
    if(!strstr(str,"://")){memmove(str+8,str,n+1);memcpy(str,"https://",8);n+=8;}
    while(n&&str[n-1]=='/')str[--n]=0;
    const char *authority=strstr(str,"://");
    if(!authority||!strchr(authority+3,'/')){memcpy(str+n,"/v1",4);n+=3;}
    CURLU *url=curl_url();char *scheme=NULL,*host=NULL,*user=NULL,*pass=NULL;
    bool ok=false;
    if(!url)goto done;
    if(curl_url_set(url,CURLUPART_URL,str,CURLU_NON_SUPPORT_SCHEME|CURLU_ALLOW_SPACE)!=CURLUE_OK||
       curl_url_get(url,CURLUPART_SCHEME,&scheme,0)!=CURLUE_OK){
        invalid(detail,"provider URL invalid");goto done;
    }
    (void)curl_url_get(url,CURLUPART_HOST,&host,0);
    (void)curl_url_get(url,CURLUPART_USER,&user,0);
    (void)curl_url_get(url,CURLUPART_PASSWORD,&pass,0);
    if((strcasecmp(scheme,"http")&&strcasecmp(scheme,"https"))||!host||(user&&*user)||pass){
        invalid(detail,"provider URL requires HTTP(S) with no credentials");goto done;
    }
    *out=str;*out_length=n;str=NULL;ok=true;
done:
    curl_free(scheme);curl_free(host);curl_free(user);curl_free(pass);curl_url_cleanup(url);free(str);return ok;
}
static yyjson_mut_val *normalized_models(yyjson_mut_doc *d,yyjson_val *raw,const char **detail){
    if(raw&&!yyjson_is_arr(raw)){invalid(detail,"models must be an array");return NULL;}
    if(yyjson_arr_size(raw)>200U){invalid(detail,"too many models");return NULL;}
    yyjson_mut_val *arr=yyjson_mut_arr(d);if(!arr)return NULL;
    const char *ids[200];size_t lengths[200],count=0,i,n;yyjson_val *row;
    yyjson_arr_foreach(raw,i,n,row){
        yyjson_val *idv=yyjson_obj_get(row,"id");const char *id=yyjson_get_str(idv);size_t idn=yyjson_get_len(idv);
        if(!id){invalid(detail,"invalid model ID");return NULL;}
        if(!trim_text(&id,&idn)||!idn||!contains_chars(id,idn,256)){invalid(detail,"model ID invalid or duplicate");return NULL;}
        for(size_t j=0;j<count;j++)if(idn==lengths[j]&&!memcmp(id,ids[j],idn)){invalid(detail,"model ID invalid or duplicate");return NULL;}
        ids[count]=id;lengths[count++]=idn;
        uint64_t ctx,out;if(!budget(row,"context_window",&ctx,detail)||!budget(row,"max_output_tokens",&out,detail))return NULL;
        if(ctx&&out>=ctx){invalid(detail,"model output exceeds context");return NULL;}
        yyjson_val *temp=yyjson_obj_get(row,"temperature");
        if(temp&&!yyjson_is_null(temp)&&(!yyjson_is_num(temp)||!isfinite(yyjson_get_num(temp))||yyjson_get_num(temp)<0||yyjson_get_num(temp)>2)){
            invalid(detail,"model temperature invalid");return NULL;
        }
        yyjson_val *thinking=yyjson_obj_get(row,"enable_thinking");
        if(thinking&&!yyjson_is_bool(thinking)){invalid(detail,"model thinking must be boolean");return NULL;}
        size_t en,fn,on;
        const char *effort=vtext(row,"reasoning_effort","medium",&en),*format=vtext(row,"reasoning_format","parsed",&fn);
        if(!choice_text(effort,en,(const char *const[]){"low","medium","high"},3)||
           !choice_text(format,fn,(const char *const[]){"parsed","raw","hidden"},3)){
            invalid(detail,"model reasoning mode invalid");return NULL;}
        const char *openai=vtext(row,"openai_reasoning_effort","default",&on);
        if(!choice_text(openai,on,(const char *const[]){"default","none","minimal","low","medium","high","xhigh","max"},8)){
            invalid(detail,"OpenAI reasoning effort invalid");return NULL;}
        yyjson_val *fast=yyjson_obj_get(row,"fast_mode"),*stream=yyjson_obj_get(row,"agent_stream");
        if((fast&&!yyjson_is_bool(fast))||(stream&&!yyjson_is_bool(stream))){invalid(detail,"model fast/stream options must be boolean");return NULL;}
        yyjson_mut_val *obj=yyjson_mut_obj(d);if(!obj||
           !add_string(d,obj,"id",id,idn)||
           !yyjson_mut_obj_add_val(d,obj,"context_window",ctx?yyjson_mut_uint(d,ctx):yyjson_mut_null(d))||
           !yyjson_mut_obj_add_val(d,obj,"max_output_tokens",out?yyjson_mut_uint(d,out):yyjson_mut_null(d))||
           !yyjson_mut_obj_add_val(d,obj,"temperature",temp?yyjson_val_mut_copy(d,temp):yyjson_mut_real(d,0.2))||
           !yyjson_mut_obj_add_bool(d,obj,"enable_thinking",thinking&&yyjson_get_bool(thinking))||
           !add_string(d,obj,"reasoning_effort",effort,en)||!add_string(d,obj,"reasoning_format",format,fn)||
           !add_string(d,obj,"openai_reasoning_effort",openai,on)||
           !yyjson_mut_obj_add_bool(d,obj,"fast_mode",fast&&yyjson_get_bool(fast))||
           !yyjson_mut_obj_add_bool(d,obj,"agent_stream",!stream||yyjson_get_bool(stream))||
           !yyjson_mut_arr_append(arr,obj))return NULL;
    }
    return arr;
}
static bool random_id(char out[37]){
    static const char digits[]="0123456789abcdef";unsigned char b[16];
    if(!vr_crypto_random_bytes(b,sizeof(b)))return false;
    b[6]=(unsigned char)((b[6]&0x0fU)|0x40U);b[8]=(unsigned char)((b[8]&0x3fU)|0x80U);
    size_t pos=0;for(size_t i=0;i<16;i++){if(i==4||i==6||i==8||i==10)out[pos++]='-';out[pos++]=digits[b[i]>>4U];out[pos++]=digits[b[i]&15U];}
    out[pos]=0;return true;
}
static yyjson_mut_val *normalize_provider(yyjson_mut_doc *d,yyjson_val *payload,const char *id,yyjson_val *previous,const char **detail){
    if(!yyjson_is_obj(payload)){invalid(detail,"provider must be a JSON object");return NULL;}
    yyjson_val *v=yyjson_obj_get(payload,"name");const char *name=yyjson_get_str(v);size_t nn=yyjson_get_len(v);
    if(!name){invalid(detail,"missing name");return NULL;}
    if(!contains_chars(name,nn,80)||!trim_text(&name,&nn)||!nn){invalid(detail,"provider name invalid");return NULL;}
    v=yyjson_obj_get(payload,"base_url");const char *base=yyjson_get_str(v);size_t bn=yyjson_get_len(v);
    if(!base){invalid(detail,"missing base_url");return NULL;}
    char *normalized_url=NULL;size_t url_n=0;
    if(!normalize_url(base,bn,&normalized_url,&url_n,detail))return NULL;
    yyjson_mut_val *result=NULL;size_t api_n=0;
    const char *api=vtext(payload,"api_type","openai",&api_n);
    if(!choice_text(api,api_n,(const char *const[]){"openai","cerebras"},2)){invalid(detail,"provider API type invalid");goto done;}
    int64_t timeout,retry;
    if(!scalar_i64(payload,"timeout_seconds",180,&timeout,detail)||!scalar_i64(payload,"max_retries",3,&retry,detail))goto done;
    if(timeout<5||timeout>1200||retry<1||retry>10){invalid(detail,"timeout or retries invalid");goto done;}
    yyjson_mut_val *models=normalized_models(d,yyjson_obj_get(payload,"models"),detail);if(!models)goto done;
    v=yyjson_obj_get(payload,"api_key");const char *key="";size_t kn=0;
    if(v&&!yyjson_is_null(v)){
        key=yyjson_get_str(v);kn=yyjson_get_len(v);
        if(!key){invalid(detail,"API key must be string or null");goto done;}
        if(!contains_chars(key,kn,8192)){invalid(detail,"API key too long");goto done;}
        if(!trim_text(&key,&kn))goto done;
    }
    yyjson_mut_val *obj=yyjson_mut_obj(d);if(!obj)goto done;
    if(!v||yyjson_is_null(v)){
        size_t prev_n;const char *prev=vtext(previous,"api_key_enc","",&prev_n);
        if(!add_string(d,obj,"api_key_enc",prev,prev_n))goto done;
    }else if(kn){
        const size_t prefix=sizeof("dbplain:v1:")-1U;char *encoded=malloc(prefix+kn+1U);if(!encoded)goto done;
        memcpy(encoded,"dbplain:v1:",prefix);memcpy(encoded+prefix,key,kn);encoded[prefix+kn]=0;
        bool ok=add_string(d,obj,"api_key_enc",encoded,prefix+kn);vr_secret_compat_free(encoded,prefix+kn);
        if(!ok)goto done;
    }else if(!add_string(d,obj,"api_key_enc","",0))goto done;
    if(!add_string(d,obj,"id",id,strlen(id))||!add_string(d,obj,"name",name,nn)||
       !add_string(d,obj,"base_url",normalized_url,url_n)||!add_string(d,obj,"api_type",api,api_n)||
       !yyjson_mut_obj_add_sint(d,obj,"timeout_seconds",timeout)||!yyjson_mut_obj_add_sint(d,obj,"max_retries",retry)||
       !yyjson_mut_obj_add_val(d,obj,"models",models))goto done;
    result=obj;
done:free(normalized_url);return result;
}
static bool selected_safe(yyjson_val *profile,yyjson_val *rows){
    size_t pn,mn;const char *p=vtext(profile,"translate_model_provider_id","",&pn),*m=vtext(profile,"translate_model_id","",&mn);
    trim_text(&p,&pn);trim_text(&m,&mn);
    if(!pn||equals(p,pn,"legacy")||equals(p,pn,"index_translate"))return true;
    size_t i,n;yyjson_val *row;
    yyjson_arr_foreach(rows,i,n,row){
        yyjson_val *id=yyjson_obj_get(row,"id");
        if(!yyjson_is_str(id)||yyjson_get_len(id)!=pn||memcmp(yyjson_get_str(id),p,pn))continue;
        size_t j,k;yyjson_val *model;
        yyjson_arr_foreach(yyjson_obj_get(row,"models"),j,k,model){
            yyjson_val *mid=yyjson_obj_get(model,"id");
            if(yyjson_is_str(mid)&&yyjson_get_len(mid)==mn&&!memcmp(yyjson_get_str(mid),m,mn))return true;
        }
    }
    return false;
}
static yyjson_doc *parse_request(const char *body,size_t length,vr_error *e){
    vr_json_document *in=NULL;char *text=NULL;size_t n=0;yyjson_doc *result=NULL;
    if(vr_json_parse(body,length,CATALOG_MAX,&in,e)&&vr_json_write_canonical(in,CATALOG_MAX,&text,&n,e))result=yyjson_read(text,n,0);
    vr_json_document_free(in);vr_secret_compat_free(text,n);return result;
}
static int provider_save(vr_db_pool *db,const char *requested_id,bool deleting,const char *body,size_t length,char **response,const char **detail,vr_error *e){
    *response=NULL;*detail=NULL;int code=500;
    yyjson_doc *input=deleting?NULL:parse_request(body,length,e),*old=NULL,*profile=NULL,*combined=NULL;
    yyjson_mut_doc *d=NULL;vr_db_transaction *tx=NULL;vr_db_result *res=NULL;
    vr_json_document *new_public=NULL;json_buffer output={0};
    char *buffer=NULL,*new_text=NULL;size_t bytes=0,new_length=0;char id[37];
    if(!deleting&&!input){code=400;*detail="invalid JSON body";goto done;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_PROVIDER_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){code=409;*detail="conflict: V1 translation provider writes are not enabled";goto done;}
    const char *target_id=requested_id;
    if(requested_id){
        if(!strcmp(requested_id,"legacy")||!strcmp(requested_id,"index_translate")){code=422;*detail=deleting?"built-in provider cannot be deleted":"built-in providers require translation settings";goto done;}
        if(!deleting&&(!*requested_id||strlen(requested_id)>128U)){code=422;*detail="invalid provider ID";goto done;}
    }else{if(!random_id(id))goto done;target_id=id;}
    if(!vr_db_transaction_begin(db,&tx,e)||!vr_db_transaction_query(tx,
       "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('app.settings:subtitle.auto_profile',0))",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext($1))",1,(const char *const[]){"subtitle.model_providers"},&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='subtitle.model_providers' FOR UPDATE",0,NULL,&res,e))goto done;
    if(vr_db_result_rows(res)){
        size_t n;const char *s=vr_db_result_value(res,0,0,&n);if(!s||n>CATALOG_MAX)goto done;old=yyjson_read(s,n,0);if(!old)goto done;
    }
    vr_db_result_free(res);res=NULL;
    yyjson_val *rows=yyjson_obj_get(yyjson_doc_get_root(old),"providers");
    if(yyjson_arr_size(rows)>200){code=422;*detail="too many stored providers";goto done;}
    d=yyjson_mut_doc_new(NULL);if(!d)goto done;
    yyjson_mut_val *obj=yyjson_mut_obj(d),*array=yyjson_mut_arr(d);if(!obj||!array)goto done;
    yyjson_val *previous=NULL,*candidate;size_t at,total;
    yyjson_arr_foreach(rows,at,total,candidate)if(eqv(yyjson_obj_get(candidate,"id"),target_id)){previous=candidate;break;}
    if(deleting&&!previous){code=422;*detail="provider does not exist";goto done;}
    yyjson_mut_val *item=deleting?NULL:normalize_provider(d,yyjson_doc_get_root(input),target_id,previous,detail);
    if(!deleting&&!item){if(*detail)code=422;goto done;}
    size_t i,n;yyjson_val *row;
    yyjson_arr_foreach(rows,i,n,row){
        /* Replace every identical ID, keep first previous secret. */
        if(eqv(yyjson_obj_get(row,"id"),target_id))continue;
        yyjson_mut_val *copy=yyjson_val_mut_copy(d,row);if(!copy||!yyjson_mut_arr_append(array,copy))goto done;
    }
    if((!deleting&&!yyjson_mut_arr_append(array,item))||!yyjson_mut_obj_add_val(d,obj,"providers",array))goto done;
    yyjson_mut_doc_set_root(d,obj);
    if(!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}')::text",0,NULL,&res,e))goto done;
    size_t len;const char *p=vr_db_result_value(res,0,0,&len);if(!p||len>CATALOG_MAX)goto done;
    profile=yyjson_read(p,len,0);if(!profile)goto done;
    vr_db_result_free(res);res=NULL;
    buffer=yyjson_mut_write(d,0,&bytes);if(!buffer||bytes>CATALOG_MAX)goto done;
    combined=yyjson_read(buffer,bytes,0);if(!combined)goto done;
    if(!selected_safe(yyjson_doc_get_root(profile),yyjson_obj_get(yyjson_doc_get_root(combined),"providers"))){
        code=409;*detail="conflict: cannot remove the global default model; select another default first";goto done;
    }
    if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.model_providers',$1::jsonb,1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=app_settings.version+1,updated_at=now()",
        1,(const char *const[]){buffer},&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(!committed)goto done;
    if(deleting){
        static const char deleted[]="{\"status\":\"deleted\"}";
        *response=malloc(sizeof(deleted));
        if(*response){memcpy(*response,deleted,sizeof(deleted));code=200;}
        goto done;
    }
    /* Original save commits before safe() projection. In particular the
     * public model byte limit can reject a stored Unicode ID post-commit. */
    new_text=yyjson_mut_val_write(item,0,&new_length);
    if(!new_text||!vr_json_parse(new_text,new_length,CATALOG_MAX,&new_public,e))goto done;
    int projected=custom_provider(new_public,vr_json_root_value(new_public),&output,detail,e);
    if(projected!=200){
        if(projected==400){code=422;if(*detail&&!strncmp(*detail,"invalid input: ",15))*detail+=15;}
        goto done;
    }
    if(!output.data||output.len<2||output.data[0]!=',')goto done;
    memmove(output.data,output.data+1,output.len);*response=output.data;output.data=NULL;code=200;
done:
    vr_db_result_free(res);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(input);yyjson_doc_free(old);yyjson_doc_free(profile);yyjson_doc_free(combined);yyjson_mut_doc_free(d);
    vr_json_document_free(new_public);vr_secret_compat_free(buffer,bytes);vr_secret_compat_free(new_text,new_length);free(output.data);
    if(!*detail)*detail="internal server error";
    return code;
}

int vr_subtitle_provider_create(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *e){
    return provider_save(db,NULL,false,body,length,response,detail,e);
}

/* The original built-in Index provider saves subtitle.translate, not the
 * custom catalog. Preserve its independent lock/version and post-commit
 * entire catalog validation, including errors from unrelated stored rows. */
static bool set_value(yyjson_mut_doc *d,yyjson_mut_val *obj,const char *key,yyjson_mut_val *value){
    yyjson_mut_val *k=yyjson_mut_strcpy(d,key);return k&&value&&yyjson_mut_obj_put(obj,k,value);
}
static bool index_positive(yyjson_val *v,int64_t fallback,int64_t min,int64_t max,const char *range_detail,int64_t *out,const char **detail){
    int64_t number=fallback;
    if(v&&!yyjson_is_null(v)){
        if(!yyjson_is_sint(v)&&!(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX))return invalid(detail,"integer configuration expected");
        number=yyjson_get_sint(v);
    }
    if(number<min||number>max)return invalid(detail,range_detail);
    *out=number;return true;
}
static int64_t index_old_int(yyjson_mut_val *obj,const char *key,int64_t fallback){
    yyjson_mut_val *v=yyjson_mut_obj_get(obj,key);
    return yyjson_mut_is_sint(v)||(yyjson_mut_is_uint(v)&&yyjson_mut_get_uint(v)<=INT64_MAX)?yyjson_mut_get_sint(v):fallback;
}
static size_t prefix_chars(const char *s,size_t n,size_t max){
    int32_t i=0;size_t count=0;
    while(i<(int32_t)n&&count<max){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)break;count++;}
    return (size_t)i;
}
static bool index_text(yyjson_mut_doc *d,yyjson_mut_val *obj,yyjson_val *options,const char *key,const char *stored_key,const char *fallback,size_t max){
    yyjson_val *v=yyjson_obj_get(options,key);const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v);
    if(!s){yyjson_mut_val *old=yyjson_mut_obj_get(obj,stored_key);s=yyjson_mut_get_str(old);n=yyjson_mut_get_len(old);}
    if(!s){s=fallback;n=strlen(fallback);}
    return set_value(d,obj,stored_key,yyjson_mut_strncpy(d,s,prefix_chars(s,n,max)));
}
static bool patch_index(yyjson_mut_doc *d,yyjson_mut_val *obj,yyjson_val *body,yyjson_val *model,const char **detail){
    int64_t timeout,tokens,batch,chars;
    if(!index_positive(yyjson_obj_get(body,"timeout_seconds"),180,15,300,"index_timeout_seconds out of supported range",&timeout,detail))return false;
    yyjson_val *t=yyjson_obj_get(model,"temperature");
    yyjson_mut_val *temp=t&&!yyjson_is_null(t)?yyjson_val_mut_copy(d,t):yyjson_mut_obj_get(obj,"index_temperature");
    if(!temp)temp=yyjson_mut_real(d,0.0);
    else if(!t||yyjson_is_null(t))temp=yyjson_mut_val_mut_copy(d,temp);
    if(!temp)return false;
    if(!yyjson_mut_is_num(temp))return invalid(detail,"index_temperature invalid");
    double num=yyjson_mut_get_num(temp);
    if(!isfinite(num)||num<0||num>2)return invalid(detail,"index_temperature outside supported range");
    if(!index_positive(yyjson_obj_get(model,"max_output_tokens"),index_old_int(obj,"index_max_tokens",4096),128,16384,
                       "index_max_tokens out of supported range",&tokens,detail))return false;
    yyjson_val *options=yyjson_obj_get(body,"options");
    if(options&&!yyjson_is_null(options)&&!yyjson_is_obj(options))return invalid(detail,"index options must be an object");
    if(!index_positive(yyjson_obj_get(options,"batch_size"),index_old_int(obj,"index_batch_size",12),1,30,
        "index_batch_size out of supported range",&batch,detail)||
       !index_positive(yyjson_obj_get(options,"context_chars"),index_old_int(obj,"index_context_chars",6000),4000,100000,
        "index_context_chars out of supported range",&chars,detail))return false;
    return set_value(d,obj,"index_temperature",temp)&&set_value(d,obj,"index_timeout_seconds",yyjson_mut_uint(d,(uint64_t)timeout))&&
        set_value(d,obj,"index_max_tokens",yyjson_mut_sint(d,tokens))&&set_value(d,obj,"index_batch_size",yyjson_mut_sint(d,batch))&&
        set_value(d,obj,"index_context_chars",yyjson_mut_sint(d,chars))&&
        index_text(d,obj,options,"domain","index_domain","视频字幕",90)&&index_text(d,obj,options,"glossary","index_glossary","",4000)&&
        index_text(d,obj,options,"instruction","index_instruction","",2000);
}
static int update_index(vr_db_pool *db,const char *body,size_t length,char **response,const char **detail,vr_error *e){
    *response=NULL;*detail=NULL;int code=500;
    yyjson_doc *input=parse_request(body,length,e),*old=NULL,*model=NULL,*catalog=NULL;
    yyjson_mut_doc *normalized=NULL,*d=NULL;vr_db_transaction *tx=NULL;vr_db_result *res=NULL;
    char *buffer=NULL,*model_raw=NULL,*catalog_raw=NULL;size_t bytes=0,model_n=0;
    if(!input){code=400;*detail="invalid JSON body";goto done;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_PROVIDER_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){code=409;*detail="conflict: V1 translation provider writes are not enabled";goto done;}
    yyjson_val *payload=yyjson_doc_get_root(input),*models=yyjson_obj_get(payload,"models");
    if(!models){code=422;*detail="built-in provider requires exactly one model";goto done;}
    normalized=yyjson_mut_doc_new(NULL);if(!normalized)goto done;
    yyjson_mut_val *array=normalized_models(normalized,models,detail);
    if(!array){if(*detail)code=422;goto done;}
    if(yyjson_mut_arr_size(array)!=1U){code=422;*detail="built-in provider requires exactly one model";goto done;}
    model_raw=yyjson_mut_val_write(yyjson_mut_arr_get_first(array),0,&model_n);
    if(!model_raw)goto done;
    model=yyjson_read(model_raw,model_n,0);if(!model)goto done;
    if(!vr_db_transaction_begin(db,&tx,e)||!vr_db_transaction_query(tx,
       "SELECT set_config('lock_timeout','250ms',true),set_config('statement_timeout','1s',true)",0,NULL,&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext($1))",1,(const char *const[]){"subtitle.translate"},&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    if(!vr_db_transaction_query(tx,"SELECT value_json::text FROM app_settings WHERE key='subtitle.translate' FOR UPDATE",0,NULL,&res,e))goto done;
    if(vr_db_result_rows(res)){
        size_t n;const char *s=vr_db_result_value(res,0,0,&n);if(!s||n>CATALOG_MAX)goto done;old=yyjson_read(s,n,0);if(!old)goto done;
    }
    vr_db_result_free(res);res=NULL;
    if(old&&yyjson_is_obj(yyjson_doc_get_root(old)))d=yyjson_doc_mut_copy(old,NULL);
    else{d=yyjson_mut_doc_new(NULL);if(d)yyjson_mut_doc_set_root(d,yyjson_mut_obj(d));}
    if(!d||!yyjson_mut_doc_get_root(d))goto done;
    if(!patch_index(d,yyjson_mut_doc_get_root(d),payload,yyjson_doc_get_root(model),detail)){if(*detail)code=422;goto done;}
    buffer=yyjson_mut_write(d,0,&bytes);if(!buffer||bytes>CATALOG_MAX)goto done;
    if(!vr_db_transaction_query(tx,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate',$1::jsonb,1)"
         " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",1,(const char *const[]){buffer},&res,e))goto done;
    vr_db_result_free(res);res=NULL;
    bool committed=vr_db_transaction_commit(tx,e);tx=NULL;if(!committed)goto done;
    int result=provider_catalog(db,&catalog_raw,detail,false,e);
    if(result!=200){if(result==400){code=422;if(*detail&&!strncmp(*detail,"invalid input: ",15))*detail+=15;}goto done;}
    catalog=yyjson_read(catalog_raw,strlen(catalog_raw),0);if(!catalog)goto done;
    yyjson_val *item=yyjson_arr_get_first(yyjson_doc_get_root(catalog));
    if(!eqv(yyjson_obj_get(item,"id"),"index_translate")){code=422;*detail="builtin translation provider projection unavailable";goto done;}
    *response=yyjson_val_write(item,0,NULL);if(*response)code=200;
done:
    vr_db_result_free(res);if(tx)vr_db_transaction_rollback(tx);
    yyjson_doc_free(input);yyjson_doc_free(old);yyjson_doc_free(model);yyjson_doc_free(catalog);yyjson_mut_doc_free(normalized);yyjson_mut_doc_free(d);
    vr_secret_compat_free(buffer,bytes);free(model_raw);free(catalog_raw);
    if(!*detail)*detail="internal server error";
    return code;
}
int vr_subtitle_provider_update(vr_db_pool *db,const char *provider_id,const char *body,size_t length,char **response,const char **detail,vr_error *e){
    if(!provider_id){*response=NULL;*detail="invalid provider ID";return 422;}
    if(!strcmp(provider_id,"index_translate"))return update_index(db,body,length,response,detail,e);
    return provider_save(db,provider_id,false,body,length,response,detail,e);
}

int vr_subtitle_provider_delete(vr_db_pool *db,const char *provider_id,char **response,const char **detail,vr_error *e){
    if(!provider_id){*response=NULL;*detail="provider does not exist";return 422;}
    return provider_save(db,provider_id,true,NULL,0,response,detail,e);
}
