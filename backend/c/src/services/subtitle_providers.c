#include "videoroll/subtitle_providers.h"
#include "videoroll/json.h"
#include "videoroll/management.h"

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
                        vr_json_value obj,const char *source,bool nonzero,vr_error *error) {
    vr_json_value value=field(in,obj,source);
    double number;
    return !vr_json_value_number(in,value,&number) || (nonzero && number==0.0) ||
            vr_json_object_copy_value(out,key,in,value,error);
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
static bool builtin(const vr_json_document *in,json_buffer *catalog,vr_error *error) {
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
        pick_number(m,"temperature",in,obj,"index_temperature",false,error) &&
        pick_number(p,"timeout_seconds",in,obj,"index_timeout_seconds",true,error) &&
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

int vr_subtitle_provider_catalog(vr_db_pool *db,char **response,
                                const char **detail,vr_error *error) {
    vr_json_document *translate=NULL,*providers=NULL;
    json_buffer catalog={0};
    int status=500;
    *response=NULL; *detail="internal server error";
    if (!setting(db,"subtitle.translate",&translate,error) ||
        !setting(db,"subtitle.model_providers",&providers,error)) goto done;
    vr_json_value rows=field(providers,vr_json_root_value(providers),"providers");
    size_t count=vr_json_value_is_array(providers,rows)?vr_json_value_size(providers,rows):0;
    if (count>200) { *detail="invalid input: provider catalog exceeds configured limit"; status=400; goto done; }
    if (!append(&catalog,"[",1) || !builtin(translate,&catalog,error)) goto done;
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
