#include "render_profile_private.h"
#include "videoroll/json.h"
#include "videoroll/subtitle_auto_profile.h"
#include <stdlib.h>
#include <string.h>

#define PROFILE_MAX (4U*1024U*1024U)

typedef enum { BOOL_FIELD,STRING_FIELD,OPTION_STRING,U8_FIELD,U32_FIELD } field_kind;
static const struct {const char *key;field_kind kind;} fields[]={
    {"burn_in",BOOL_FIELD},{"soft_sub",BOOL_FIELD},{"video_codec",STRING_FIELD},
    {"use_intel_gpu",BOOL_FIELD},{"video_crf",U8_FIELD},{"video_preset",OPTION_STRING},
    {"use_nvenc",BOOL_FIELD},{"rate_control",OPTION_STRING},{"bitrate_kbps",U32_FIELD},{"ass_style",STRING_FIELD}
};
static const char defaults[]="{\"burn_in\":true,\"soft_sub\":false,\"video_codec\":\"h264\","
    "\"use_intel_gpu\":false,\"video_crf\":null,\"video_preset\":null,\"rate_control\":null,"
    "\"bitrate_kbps\":null,\"ass_style\":\"clean_white\"}";

static bool parse(const char *json,vr_json_document **out,vr_error *error) {
    if(!json) json="{}";
    return vr_json_parse(json,strlen(json),PROFILE_MAX,out,error);
}

static bool valid(const vr_json_document *doc,vr_json_value value,field_kind type){
    uint64_t n;
    bool flag;
    const char *text;
    size_t bytes;
    if(!value) return true;
    switch(type){
    case BOOL_FIELD: return vr_json_value_is_bool(doc,value,&flag);
    case STRING_FIELD: return vr_json_value_is_string(doc,value,&text,&bytes);
    case OPTION_STRING:
        return vr_json_value_is_null(doc,value)||vr_json_value_is_string(doc,value,&text,&bytes);
    case U8_FIELD: case U32_FIELD:
        return vr_json_value_is_null(doc,value)||
            (vr_json_value_u64(doc,value,&n)&&n<=(type==U8_FIELD?UINT8_MAX:UINT32_MAX));
    }
    return false;
}

static bool apply(vr_json_document *out,const vr_json_document *doc,vr_json_value object,
    bool required,bool *invalid_override,vr_error *error){
    if(!vr_json_value_is_object(doc,object)){
        if(required) vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid render profile object");
        return !required;
    }
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);++i){
        vr_json_value v=vr_json_object_get_value(doc,object,fields[i].key);
        if(!valid(doc,v,fields[i].kind)){
            if(invalid_override)*invalid_override=true;
            if(required) vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid render profile field %s",fields[i].key);
            return !required; /* Ignore the complete saved profile on a type mismatch. */
        }
    }
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);++i){
        vr_json_value v=vr_json_object_get_value(doc,object,fields[i].key);
        if(v&&!vr_json_object_copy_value(out,fields[i].key,doc,v,error)) return false;
    }
    return true;
}

static bool resolve(const char *saved,const char *workflow,const char *frozen,
    vr_dispatch_profile *out,bool *invalid_override,vr_error *error){
    memset(out,0,sizeof(*out));
    vr_json_document *settings=NULL,*config=NULL,*profile=NULL;
    char *normalized=NULL;
    size_t n;
    bool okay=false,standalone=false,legacy=false;
    if(!parse(workflow,&config,error)||!parse(defaults,&profile,error)) goto done;
    if(frozen){
        if(!parse(frozen,&settings,error)||!apply(profile,settings,vr_json_root_value(settings),true,NULL,error)) goto done;
    }else{
        (void)vr_json_object_bool(config,"standalone_subtitle_runtime_profile",&standalone);
        (void)vr_json_object_bool(config,"legacy_auto_runtime_profile",&legacy);
        if(standalone||legacy){
            if(!saved) saved="{}";
            if(!vr_subtitle_auto_profile_normalize(saved,strlen(saved),&normalized,error)) goto done;
            saved=normalized;
        }
        if(!parse(saved,&settings,error)||!apply(profile,settings,vr_json_root_value(settings),false,NULL,error)) goto done;
        vr_json_value overrides=vr_json_object_get_value(config,vr_json_root_value(config),"render");
        if(vr_json_value_is_object(config,overrides)&&!apply(profile,config,overrides,true,invalid_override,error)) goto done;
    }
    okay=vr_json_object_bool(profile,"burn_in",&out->burn_in)&&
        vr_json_object_bool(profile,"soft_sub",&out->soft_sub)&&vr_json_write(profile,&out->json,&n,error);
done:
    free(normalized);vr_json_document_free(profile);vr_json_document_free(config);vr_json_document_free(settings);
    return okay;
}

bool vr_dispatch_profile_resolve(const char *saved,const char *workflow,const char *frozen,
    vr_dispatch_profile *out,vr_error *error){
    return resolve(saved,workflow,frozen,out,NULL,error);
}

static bool font_scales(const char *saved,const char *workflow,uint32_t scales[2],
    bool *invalid_override,vr_error *error){
    static const char *const keys[]={"primary_font_scale_percent","secondary_font_scale_percent"};
    vr_json_document *global=NULL,*config=NULL;
    bool okay=false;
    if(!parse(saved,&global,error)||!parse(workflow,&config,error)) goto done;
    vr_json_value root=vr_json_root_value(config);
    vr_json_value sub=vr_json_object_get_value(config,root,"subtitle");
    vr_json_value render=vr_json_object_get_value(config,root,"render");
    for(size_t i=0;i<2;++i){
        int64_t n=100;
        vr_json_value v=vr_json_object_get_value(config,render,keys[i]);
        if(!v) v=vr_json_object_get_value(config,sub,keys[i]);
        const vr_json_document *source=config;
        if(!v){source=global;v=vr_json_object_get_value(global,vr_json_root_value(global),keys[i]);}
        if((v&&!vr_json_value_i64(source,v,&n))||n<25||n>300){
            if(invalid_override&&source==config)*invalid_override=true;
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"subtitle font scales must be 25..300");goto done;
        }
        scales[i]=(uint32_t)n;
    }
    okay=true;
done:
    vr_json_document_free(config);vr_json_document_free(global);return okay;
}

bool vr_render_font_scales(const char *saved,const char *workflow,uint32_t scales[2],vr_error *error){
    return font_scales(saved,workflow,scales,NULL,error);
}

bool vr_subtitle_render_profile_resolve(const char *saved,const char *workflow,
    vr_dispatch_profile *out,uint32_t scales[2],bool *invalid_override,vr_error *error){
    *invalid_override=false;
    return resolve(saved,workflow,NULL,out,invalid_override,error)&&
        font_scales(saved,workflow,scales,invalid_override,error);
}
