#include "videoroll/subtitle_knowledge_validate.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define KNOWLEDGE_BODY_MAX (2U*1024U*1024U)
enum {TYPE,TARGET,TERM,TRANSLATION,DOMAIN,ALIASES,TITLE,CONTENT,DESCRIPTION,SOURCES,CONFIDENCE,STATUS,CREATED,FIELD_COUNT};
static const char *const fields[FIELD_COUNT]={
    "item_type","target_lang","term","translation","domain","aliases",
    "title","content","description","sources","confidence","status","created_by"
};
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static bool literal(yyjson_val *value,const char *wanted) {
    return yyjson_is_str(value)&&yyjson_get_len(value)==strlen(wanted)&&
           !memcmp(yyjson_get_str(value),wanted,strlen(wanted));
}
static bool blank(yyjson_val *value) {
    if(!value)return true; /* all relevant fields default empty */
    size_t start=0,n=0;
    return !vr_management_trim_unicode_space(yyjson_get_str(value),yyjson_get_len(value),&start,&n)||!n;
}
/* Serde's recursive Value source objects have a 127-container limit,
 * including typed enclosing object and sources sequence. Ignored
 * unknown fields do not materialize a Value and are not walked here. */
static bool source_depth(yyjson_val *value,unsigned ancestors,const atomic_bool *cancelled) {
    if(!alive(cancelled))return false;
    if(!yyjson_is_arr(value)&&!yyjson_is_obj(value))return true;
    if(ancestors>=127U)return false;
    size_t i,n;yyjson_val *v,*k;
    if(yyjson_is_arr(value)){
        yyjson_arr_foreach(value,i,n,v)if(!source_depth(v,ancestors+1U,cancelled))return false;
    }else{
        yyjson_obj_foreach(value,i,n,k,v)if(!source_depth(v,ancestors+1U,cancelled))return false;
    }
    return true;
}
static bool semantic(yyjson_val *const values[],const atomic_bool *cancelled,const char **detail) {
    size_t i,n; yyjson_val *value;
    bool term=!values[TYPE]||literal(values[TYPE],"term");
    bool document=literal(values[TYPE],"document");
    if(!term&&!document){*detail="invalid input: item_type must be term or document";return false;}
    if(term&&blank(values[TERM])){*detail="invalid input: term is required for term items";return false;}
    if(term&&blank(values[TRANSLATION])){*detail="invalid input: translation is required for term items";return false;}
    if(document&&blank(values[TITLE])&&blank(values[CONTENT])){*detail="invalid input: title or content is required for document items";return false;}
    double confidence=values[CONFIDENCE]?yyjson_get_num(values[CONFIDENCE]):1.0;
    if(!isfinite(confidence)||confidence<0.0||confidence>1.0){*detail="invalid input: confidence must be between 0 and 1";return false;}
    if(values[SOURCES]){
        yyjson_arr_foreach(values[SOURCES],i,n,value){
            if(!alive(cancelled))return false;
            if(!yyjson_is_obj(value)){*detail="invalid input: sources must contain objects";return false;}
        }
    }
    return true;
}
int vr_knowledge_upsert_check(const char *body,size_t length,const atomic_bool *cancelled,
                                 const char **detail,bool *plain) {
    if(!detail||!plain)return 500;
    *detail="Failed to parse the request body as JSON";*plain=true;
    if(!alive(cancelled)){*plain=false;*detail="knowledge validation interrupted";return 503;}
    if(!body||length>KNOWLEDGE_BODY_MAX)return length>KNOWLEDGE_BODY_MAX?413:400;
    yyjson_doc *doc=yyjson_read(body,length,0);
    if(!doc)return 400;
    yyjson_val *root=yyjson_doc_get_root(doc),*values[FIELD_COUNT]={0},*key,*value;
    size_t i,n;bool typed=false,extra=false;
    int status=422;
    *detail="Failed to deserialize the JSON body into the target type";
    if(yyjson_is_obj(root)){
        typed=true;
        yyjson_obj_foreach(root,i,n,key,value){
            if(!alive(cancelled)){typed=false;break;}
            for(size_t f=0;f<FIELD_COUNT;f++){
                if(!literal(key,fields[f]))continue;
                if(values[f])typed=false;
                values[f]=value;break;
            }
            if(!typed)break;
        }
    }else if(yyjson_is_arr(root)){
        typed=true;
        yyjson_arr_foreach(root,i,n,value){
            if(i>=FIELD_COUNT){extra=true;break;}
            values[i]=value;
        }
    }
    if(!typed)goto done;
    for(size_t f=0;f<FIELD_COUNT;f++){
        value=values[f];if(!value)continue; /* serde(default) */
        if(f==ALIASES||f==SOURCES){
            if(!yyjson_is_arr(value))goto done;
            yyjson_val *element;
            yyjson_arr_foreach(value,i,n,element){
                if(!alive(cancelled))goto done;
                if(f==ALIASES&&!yyjson_is_str(element))goto done;
                if(f==SOURCES&&!source_depth(element,2U,cancelled)){
                    status=400;*detail="Failed to parse the request body as JSON";goto done;
                }
            }
        }else if(f==CONFIDENCE){
            if(!yyjson_is_num(value))goto done;
        }else if(!yyjson_is_str(value))goto done;
    }
    if(extra){status=400;*detail="Failed to parse the request body as JSON: trailing characters";goto done;}
    *plain=false;
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"1")&&strcmp(gate,"true"))){status=409;*detail="conflict: V1 knowledge writes disabled";goto done;}
    status=400;
    if(!semantic(values,cancelled,detail))goto done;
    status=200;*detail=NULL;
done:
    yyjson_doc_free(doc);
    if(!alive(cancelled)){status=503;*plain=false;*detail="knowledge validation interrupted";}
    return status;
}

int vr_knowledge_upsert_validate(const char *body,size_t length,const atomic_bool *cancelled,
                                 const char **detail,bool *plain){
    int status=vr_knowledge_upsert_check(body,length,cancelled,detail,plain);
    if(status!=200)return status;
    *detail="knowledge write requires embedding and persistence parity";
    return 501;
}


/* Import first materializes a serde_json::Value, so duplicate string keys
 * are last-wins, and defaults are applied only to missing fields. The
 * direct typed HTTP request path deliberately keeps duplicate rejection. */
static bool nonempty_string(yyjson_val *v){return yyjson_is_str(v)&&!blank(v);}
static yyjson_mut_val *import_aliases(yyjson_mut_doc *doc,yyjson_val *value,
                                       const atomic_bool *cancelled,bool *bounded){
    if(!value)return yyjson_mut_arr(doc);
    if(yyjson_is_arr(value))return yyjson_val_mut_copy(doc,value);
    yyjson_mut_val *arr=yyjson_mut_arr(doc);
    if(!arr)return NULL;
    const char *s=yyjson_get_str(value);size_t n=yyjson_get_len(value),at=0,count=0;
    while(at<=n){
        if(!alive(cancelled))return NULL;
        size_t end=at,begin=0,trim=0;
        while(end<n&&s[end]!='|'&&s[end]!=';')end++;
        if(!vr_management_trim_unicode_space(s+at,end-at,&begin,&trim))return NULL;
        if(trim){
            if(++count>65536U){*bounded=true;return NULL;}
            yyjson_mut_val *item=yyjson_mut_strncpy(doc,s+at+begin,trim);
            if(!item||!yyjson_mut_arr_append(arr,item))return NULL;
        }
        if(end==n)break;
        at=end+1U;
    }
    return arr;
}
int vr_knowledge_import_prepare_row(const char *body,size_t length,const char *lang,size_t lang_len,
                                    const char *domain,size_t domain_len,const atomic_bool *cancelled,
                                    char **prepared,const char **detail){
    if(!prepared||!detail)return 500;
    *prepared=NULL;*detail="internal server error";
    if(!body||!lang||!domain||lang_len>40U||domain_len>200U)return 500;
    if(length>8U*1024U*1024U){*detail="knowledge import row exceeds bound";return 503;}
    if(!alive(cancelled)){*detail="knowledge import interrupted";return 503;}
    yyjson_doc *doc=yyjson_read(body,length,0);
    yyjson_mut_doc *output=NULL;
    int status=400;
    *detail="invalid input: knowledge import item schema invalid";
    if(!doc)goto done;
    if(yyjson_doc_get_val_count(doc)>262144U){status=503;*detail="knowledge import row exceeds shape bound";goto done;}
    yyjson_val *root=yyjson_doc_get_root(doc),*values[FIELD_COUNT]={0},*key,*v;
    size_t i,n;
    if(!yyjson_is_obj(root)||!source_depth(root,0U,cancelled))goto done;
    yyjson_obj_foreach(root,i,n,key,v){
        if(!alive(cancelled))goto done;
        for(size_t f=0;f<FIELD_COUNT;f++)if(literal(key,fields[f])){values[f]=v;break;}
    }
    bool term=!yyjson_is_str(values[TYPE])||literal(values[TYPE],"term");
    bool document=literal(values[TYPE],"document");
    if((term&&(!nonempty_string(values[TERM])||!nonempty_string(values[TRANSLATION])))||
       (document&&!nonempty_string(values[TITLE])&&!nonempty_string(values[CONTENT]))){
        status=204;*detail="skipped";goto done;
    }
    for(size_t f=0;f<FIELD_COUNT;f++){
        v=values[f];if(!v)continue;
        if(f==ALIASES||f==SOURCES){
            if(f==ALIASES&&yyjson_is_str(v))continue;
            if(!yyjson_is_arr(v))goto done;
            yyjson_val *item;
            yyjson_arr_foreach(v,i,n,item){
                if(!alive(cancelled))goto done;
                if(f==ALIASES&&!yyjson_is_str(item))goto done;
            }
        }else if(f==CONFIDENCE){if(!yyjson_is_num(v))goto done;}
        else if(!yyjson_is_str(v))goto done;
    }
    if(!semantic(values,cancelled,detail))goto done;
    status=500;*detail="internal server error";
    output=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj=output?yyjson_mut_obj(output):NULL;
    if(!obj)goto done;
    yyjson_mut_doc_set_root(output,obj);
    for(size_t f=0;f<FIELD_COUNT;f++){
        if(!alive(cancelled))goto done;
        yyjson_mut_val *item=NULL;v=values[f];
        if(f==ALIASES){
            bool bounded=false;
            item=import_aliases(output,v,cancelled,&bounded);
            if(bounded){status=503;*detail="knowledge import aliases exceed bound";goto done;}
        }
        else if(v)item=yyjson_val_mut_copy(output,v);
        else if(f==SOURCES)item=yyjson_mut_arr(output);
        else if(f==CONFIDENCE)item=yyjson_mut_real(output,1.0);
        else if(f==TARGET)item=yyjson_mut_strncpy(output,lang,lang_len);
        else if(f==DOMAIN)item=yyjson_mut_strncpy(output,domain,domain_len);
        else item=yyjson_mut_strcpy(output,f==TYPE?"term":f==STATUS?"approved":f==CREATED?"bulk:import":"");
        if(!item||!yyjson_mut_obj_add_val(output,obj,fields[f],item))goto done;
    }
    size_t bytes=0;
    *prepared=yyjson_mut_write(output,0,&bytes);
    if(!*prepared||bytes>32U*1024U*1024U){
        free(*prepared);*prepared=NULL;status=503;*detail="knowledge import prepared row exceeds bound";goto done;
    }
    status=200;*detail="ready";
done:
    yyjson_mut_doc_free(output);yyjson_doc_free(doc);
    if(!alive(cancelled)){free(*prepared);*prepared=NULL;*detail="knowledge import interrupted";status=503;}
    return status;
}
