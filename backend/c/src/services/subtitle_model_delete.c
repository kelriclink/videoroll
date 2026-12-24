#include "videoroll/subtitle_model_delete.h"
#include "videoroll/management.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unicode/utf8.h>

#define DELETE_HOLD "{\"detail\":\"model deletion execution is not migrated\"}"
static bool alnum_ascii(unsigned char c){
    return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9');
}
static bool name_valid(const char *name,size_t length){
    size_t start=0,n=0;
    if(!vr_management_trim_unicode_space(name,length,&start,&n)||!n||n>64U)return false;
    const unsigned char *s=(const unsigned char*)name+start;
    if(!alnum_ascii(s[0]))return false;
    for(size_t i=0;i<n;i++)if(!alnum_ascii(s[i])&&s[i]!='.'&&s[i]!='_'&&s[i]!='-')return false;
    return true;
}
/* Do not reinterpret path bytes here. A valid UTF-8 single matched
 * segment is enough for pure name validation; uncertain URI artifacts
 * are held rather than claiming an Axum extractor response. */
static bool ordinary(const char *name,size_t length){
    if(!name||!length||length>INT32_MAX||memchr(name,0,length)||
       memchr(name,'/',length)||memchr(name,'%',length)||memchr(name,'?',length))
        return false;
    for(int32_t i=0;i<(int32_t)length;){
        UChar32 cp;U8_NEXT((const uint8_t*)name,i,(int32_t)length,cp);
        if(cp<0)return false;
    }
    return true;
}
unsigned int vr_subtitle_model_delete_preflight(bool embedding,const char *name,size_t length,
                                                const char **body){
    if(!body)return 500;
    *body=DELETE_HOLD;
    if(!ordinary(name,length))return 501;
    /* Rust Whisper validates the name first; embedding checks the gate
     * first. Read only the original opt-in, never a model dir/config. */
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    bool enabled=gate&&(!strcmp(gate,"1")||!strcmp(gate,"true"));
    if(embedding&&!enabled){
        *body="{\"detail\":\"conflict: V1 embedding model deletion disabled\"}";
        return 409;
    }
    if(!name_valid(name,length)){
        *body=embedding?"{\"detail\":\"invalid input: invalid model name (allowed: [A-Za-z0-9._-], max 64 chars)\"}":
                        "{\"detail\":\"invalid input: invalid model name\"}";
        return 400;
    }
    if(!enabled){
        *body="{\"detail\":\"conflict: V1 model deletion disabled\"}";
        return 409;
    }
    /* No candidate metadata, canonical path, root, or removal checked. */
    return 501;
}
