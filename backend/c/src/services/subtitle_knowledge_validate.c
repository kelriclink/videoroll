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
int vr_knowledge_upsert_validate(const char *body,size_t length,const atomic_bool *cancelled,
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
    bool term=!values[TYPE]||literal(values[TYPE],"term");
    bool document=literal(values[TYPE],"document");
    status=400;
    if(!term&&!document){*detail="invalid input: item_type must be term or document";goto done;}
    if(term&&blank(values[TERM])){*detail="invalid input: term is required for term items";goto done;}
    if(term&&blank(values[TRANSLATION])){*detail="invalid input: translation is required for term items";goto done;}
    if(document&&blank(values[TITLE])&&blank(values[CONTENT])){*detail="invalid input: title or content is required for document items";goto done;}
    double confidence=values[CONFIDENCE]?yyjson_get_num(values[CONFIDENCE]):1.0;
    if(!isfinite(confidence)||confidence<0.0||confidence>1.0){*detail="invalid input: confidence must be between 0 and 1";goto done;}
    if(values[SOURCES]){
        yyjson_arr_foreach(values[SOURCES],i,n,value){
            if(!alive(cancelled))goto done;
            if(!yyjson_is_obj(value)){*detail="invalid input: sources must contain objects";goto done;}
        }
    }
    /* Do not load embedding config, decode API key, invoke provider,
     * normalize/insert knowledge or fabricate successful vectors. */
    status=501;*detail="knowledge write requires embedding and persistence parity";
done:
    yyjson_doc_free(doc);
    if(!alive(cancelled)){status=503;*plain=false;*detail="knowledge validation interrupted";}
    return status;
}
