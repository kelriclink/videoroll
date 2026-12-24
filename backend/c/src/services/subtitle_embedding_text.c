#include "videoroll/subtitle_embedding_text.h"
#include "videoroll/management.h"
#include "videoroll/crypto.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

static bool qualified(vr_embedding_text_span span,size_t *total){
    if(!span.data||span.length>VR_EMBEDDING_TEXT_MAX_BYTES-*total)return false;
    for(int32_t i=0;i<(int32_t)span.length;){
        UChar32 cp;U8_NEXT((const uint8_t *)span.data,i,(int32_t)span.length,cp);
        if(cp<0)return false;
    }
    *total+=span.length;return true;
}
static void append(char *buffer,size_t *used,const char *value,size_t length){
    memcpy(buffer+*used,value,length);*used+=length;
}
bool vr_subtitle_embedding_text(const vr_embedding_text_fields *fields,
        const vr_embedding_text_span *aliases,size_t count,vr_embedding_alias_policy policy,
        char **text,size_t *length,char hash[65]){
    if(!text||!length||!hash)return false;
    *text=NULL;*length=0U;hash[0]='\0';
    if(!fields||count>VR_EMBEDDING_TEXT_MAX_ALIASES||
       (count&&!aliases)||(unsigned)policy>(unsigned)VR_EMBEDDING_ALIASES_PROMOTE)return false;
    /* Exact label order from subtitle_embedding_infer_v1::embed_text.
     * Line 4 is the joined aliases, not a single value. */
    static const char *const labels[]={"type: ","domain: ","term: ","translation: ",
        "aliases: ","title: ","description: ","content: "};
    vr_embedding_text_span values[]={fields->kind,fields->domain,fields->term,fields->translation,
        {"",0U},fields->title,fields->description,fields->content};
    size_t bytes=0U;
    for(size_t i=0;i<8U;++i)if(!qualified(values[i],&bytes))return false;
    for(size_t i=0;i<count;++i){
        if(!aliases[i].data){
            if(aliases[i].length||policy==VR_EMBEDDING_ALIASES_CREATE)return false;
        }else if(!qualified(aliases[i],&bytes))return false;
    }
    /* Worst-case materialized labels, separators and line joins. Hold
     * overbudget even if later line trimming might substantially reduce it. */
    size_t overhead=16U*8U+2U*count+8U;
    if(overhead>VR_EMBEDDING_TEXT_MAX_BYTES-bytes)return false;
    char *buffer=malloc(bytes+overhead+1U);
    if(!buffer)return false;
    size_t used=0U;
    for(size_t i=0;i<8U;++i){
        size_t prior=used;
        if(used)append(buffer,&used,"\n",1U);
        size_t line=used;
        append(buffer,&used,labels[i],strlen(labels[i]));
        if(i==4U){
            bool first=true;
            for(size_t j=0;j<count;++j){
                vr_embedding_text_span alias=aliases[j];
                if(!alias.data)continue;
                size_t start=0U,n=alias.length;
                if(policy!=VR_EMBEDDING_ALIASES_CREATE){
                    if(!vr_management_trim_unicode_space(alias.data,alias.length,&start,&n))goto fail;
                    if(!n)continue;
                    if(policy==VR_EMBEDDING_ALIASES_PROMOTE){alias.data+=start;alias.length=n;}
                }
                if(!alias.length)continue;
                if(!first)append(buffer,&used,", ",2U);
                append(buffer,&used,alias.data,alias.length);first=false;
            }
        }else append(buffer,&used,values[i].data,values[i].length);
        size_t start=0U,n=0U;
        if(!vr_management_trim_unicode_space(buffer+line,used-line,&start,&n))goto fail;
        if(!n||buffer[line+start+n-1U]==':'){used=prior;continue;}
        if(start)memmove(buffer+line,buffer+line+start,n);
        used=line+n;
    }
    /* The source trims the final join too. Keep spans/NULs, never strlen. */
    size_t start=0U,n=0U;
    if(!vr_management_trim_unicode_space(buffer,used,&start,&n))goto fail;
    if(start)memmove(buffer,buffer+start,n);
    buffer[n]='\0';
    unsigned char digest[32];static const char hex[]="0123456789abcdef";
    if(!vr_crypto_sha256((const unsigned char *)buffer,n,digest))goto fail;
    for(size_t i=0;i<sizeof(digest);++i){
        hash[2U*i]=hex[digest[i]>>4U];hash[2U*i+1U]=hex[digest[i]&15U];
    }
    hash[64]='\0';*text=buffer;*length=n;return true;
fail:
    free(buffer);return false;
}
