#include "videoroll/sau_import_policy.h"
#include "yyjson.h"
#include <stdbool.h>
#include <string.h>

#define MAX_STATE (1024U*1024U)
/* serde_json default recursion limit: at most 127 simultaneously open
 * containers, root included. Bound nesting before allocation; yyjson
 * subsequently validates all JSON syntax/UTF-8 independently. */
static bool depth_allowed(const unsigned char *bytes,size_t length){
    size_t depth=0;
    bool quoted=false,escaped=false;
    for(size_t i=0;i<length;++i){
        unsigned char c=bytes[i];
        if(quoted){
            if(escaped)escaped=false;
            else if(c=='\\')escaped=true;
            else if(c=='"')quoted=false;
            continue;
        }
        if(c=='"')quoted=true;
        else if(c=='{'||c=='['){if(++depth>=128U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !quoted&&!depth;
}
static bool key_matches(yyjson_val *key,const char *name,size_t length){
    return yyjson_get_len(key)==length&&!memcmp(yyjson_get_str(key),name,length);
}
vr_sau_import_result vr_sau_import_shape(const unsigned char *bytes,size_t length){
    if(length>MAX_STATE)return VR_SAU_IMPORT_TOO_LARGE;
    if(!bytes||!depth_allowed(bytes,length))return VR_SAU_IMPORT_INVALID_JSON;
    yyjson_doc *doc=yyjson_read((const char *)bytes,length,YYJSON_READ_NOFLAG);
    if(!doc)return VR_SAU_IMPORT_INVALID_JSON;
    yyjson_val *root=yyjson_doc_get_root(doc);
    vr_sau_import_result result=VR_SAU_IMPORT_OK;
    if(!yyjson_is_obj(root)){result=VR_SAU_IMPORT_ROOT_OBJECT;goto done;}
    /* Rust serde_json::Value retains the final occurrence of duplicate keys.
     * Match exact decoded key bytes, including embedded NUL distinctions. */
    yyjson_obj_iter iter=yyjson_obj_iter_with(root);
    yyjson_val *key,*cookies=NULL,*origins=NULL;
    while((key=yyjson_obj_iter_next(&iter))!=NULL){
        yyjson_val *value=yyjson_obj_iter_get_val(key);
        if(key_matches(key,"cookies",7U))cookies=value;
        else if(key_matches(key,"origins",7U))origins=value;
    }
    if(!yyjson_is_arr(cookies))result=VR_SAU_IMPORT_COOKIES_ARRAY;
    else if(origins&&!yyjson_is_arr(origins))result=VR_SAU_IMPORT_ORIGINS_ARRAY;
done:
    yyjson_doc_free(doc);
    return result;
}
const char *vr_sau_import_error(vr_sau_import_result result){
    switch(result){
    case VR_SAU_IMPORT_OK:return NULL;
    case VR_SAU_IMPORT_TOO_LARGE:return "storage_state exceeds 1 MiB";
    case VR_SAU_IMPORT_INVALID_JSON:return "storage_state must be valid UTF-8 JSON";
    case VR_SAU_IMPORT_ROOT_OBJECT:return "storage_state root must be an object";
    case VR_SAU_IMPORT_COOKIES_ARRAY:return "storage_state must contain a cookies array";
    case VR_SAU_IMPORT_ORIGINS_ARRAY:return "storage_state origins must be an array";
    }
    return "storage_state must be valid UTF-8 JSON";
}
