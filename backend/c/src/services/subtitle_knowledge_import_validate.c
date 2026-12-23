#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/dictionary_import_core.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define KNOWLEDGE_IMPORT_ROWS 2000U
typedef struct {
    const char *file;size_t file_len;
    char filename[256],format[21],lang[41],domain[201];
    size_t format_len,lang_len,domain_len;
    const char *detail;
    const atomic_bool *cancelled;
    bool file_present;
} form;
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static bool utf8(const char *raw,size_t length){
    if(!raw||length>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)length;){UChar32 cp;U8_NEXT((const uint8_t*)raw,i,(int32_t)length,cp);if(cp<0)return false;}
    return true;
}
/* Multer text fields decode UTF-8 lossily. Limit decoded bytes, never
 * retain a prefix. A conservative raw oversize refusal is documented. */
static bool field_text(char *out,size_t capacity,size_t *stored,const char *bytes,size_t length) {
    if(length>=capacity)return false;
    size_t used=0;
    for(int32_t i=0;i<(int32_t)length;){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t*)bytes,i,(int32_t)length,cp);
        const char *s=cp<0?"\xef\xbf\xbd":bytes+start;size_t n=cp<0?3U:(size_t)(i-start);
        if(n>=capacity-used)return false;
        memcpy(out+used,s,n);used+=n;
    }
    out[used]='\0';*stored=used;return true;
}
static int field(void *context,const char *name,const char *filename,bool filename_present,const char *data,size_t length){
    form *f=context;
    if(!strcmp(name,"file")&&!f->file_present){
        const char *n=filename_present?filename:"knowledge";
        if(length>VR_KNOWLEDGE_IMPORT_FILE_MAX){f->detail="invalid input: knowledge import file exceeds 5 MiB";return 400;}
        if(strlen(n)>=sizeof(f->filename)){f->detail="invalid input: knowledge import form field too long";return 400;}
        memcpy(f->filename,n,strlen(n)+1U);f->file=data;f->file_len=length;f->file_present=true;return 200;
    }
    bool okay;
    if(!strcmp(name,"import_format"))okay=field_text(f->format,sizeof(f->format),&f->format_len,data,length);
    else if(!strcmp(name,"target_lang"))okay=field_text(f->lang,sizeof(f->lang),&f->lang_len,data,length);
    else if(!strcmp(name,"domain"))okay=field_text(f->domain,sizeof(f->domain),&f->domain_len,data,length);
    else {f->detail="invalid input: unexpected knowledge import form field";return 400;}
    if(!okay){f->detail="invalid input: knowledge import form field too long";return 400;}
    return 200;
}
static bool eq_ascii_lower(const char *s,size_t n,const char *lower){
    if(strlen(lower)!=n)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)s[i];if(c>='A'&&c<='Z')c=(unsigned char)(c+('a'-'A'));
        if(c!=(unsigned char)lower[i])return false;
    }
    return true;
}
static const char *format_resolve(const form *f){
    size_t start=0,n=0;
    if(!vr_management_trim_unicode_space(f->format,f->format_len,&start,&n))return NULL;
    const char *s=f->format+start;
    if(!n||eq_ascii_lower(s,n,"auto")){
        const char *end=f->filename+strlen(f->filename);
        while(end>f->filename&&end[-1]=='/')--end;
        const char *base=end;
        while(base>f->filename&&base[-1]!='/')--base;
        const char *dot=end;
        while(dot>base&&dot[-1]!='.')--dot;
        if(dot==base||dot==base+1U)return NULL;
        s=dot;n=(size_t)(end-dot);
    }
    if(eq_ascii_lower(s,n,"json"))return "json";
    if(eq_ascii_lower(s,n,"csv"))return "csv";
    if(eq_ascii_lower(s,n,"srt"))return "srt";
    return NULL;
}
static bool value_depth(yyjson_val *value,unsigned ancestors,const atomic_bool *cancelled){
    if(!alive(cancelled))return false;
    if(!yyjson_is_obj(value)&&!yyjson_is_arr(value))return true;
    if(ancestors>=127U)return false;
    size_t i,n;yyjson_val *k,*v;
    if(yyjson_is_arr(value)){yyjson_arr_foreach(value,i,n,v)if(!value_depth(v,ancestors+1U,cancelled))return false;}
    else {yyjson_obj_foreach(value,i,n,k,v)if(!value_depth(v,ancestors+1U,cancelled))return false;}
    return true;
}
static int json_guard(const char *s,size_t n,const atomic_bool *cancelled,const char **detail){
    yyjson_doc *doc=yyjson_read(s,n,0);
    if(!doc){*detail="invalid input: invalid knowledge import JSON";return 400;}
    yyjson_val *root=yyjson_doc_get_root(doc),*entries=root,*k,*v;size_t i,count;int status=501;
    if(!value_depth(root,0U,cancelled)){*detail="invalid input: invalid knowledge import JSON";status=400;goto done;}
    if(yyjson_is_obj(root)){
        yyjson_obj_foreach(root,i,count,k,v)if(yyjson_is_str(k)&&yyjson_get_len(k)==5U&&!memcmp(yyjson_get_str(k),"items",5U))entries=v;
    }
    if(!yyjson_is_arr(entries)){*detail="invalid input: JSON import must be an array or object with items array";status=400;goto done;}
    size_t objects=0;
    yyjson_arr_foreach(entries,i,count,v){
        if(!alive(cancelled))break;
        if(yyjson_is_obj(v)&&++objects>KNOWLEDGE_IMPORT_ROWS){*detail="invalid input: knowledge import contains more than 2000 items";status=400;break;}
    }
done:
    yyjson_doc_free(doc);return status;
}
/* Count original SRT chunks using normalized CRLF/CR and UTF-8 byte lengths,
 * no text/document materialization. Rust strips first numeric cue and then
 * timestamp line; emits at 50 cues or accumulated length >4000. */
static bool numeric(const char *s,size_t n){
    if(!n)return false;
    for(size_t i=0;i<n;i++)if(s[i]<'0'||s[i]>'9')return false;
    return true;
}
static bool arrow(const char *s,size_t n){
    for(size_t i=0;i+3U<=n;i++)if(!memcmp(s+i,"-->",3U))return true;
    return false;
}
static size_t cue_length(const char *s,size_t n){
    size_t at=0,bytes=0,lines=0;bool first=true,maybe_timestamp=true;
    while(at<=n){
        const char *end=memchr(s+at,'\n',n-at);
        size_t finish=end?(size_t)(end-s):n,begin=0,len=0;
        if(vr_management_trim_unicode_space(s+at,finish-at,&begin,&len)&&len){
            const char *text=s+at+begin;
            if(first&&numeric(text,len)){first=false;}
            else if(maybe_timestamp&&arrow(text,len)){first=false;maybe_timestamp=false;}
            else {first=false;maybe_timestamp=false;bytes+=len+(lines?1U:0U);lines++;}
        }
        if(!end)break;
        at=finish+1U;
    }
    return bytes;
}
static int srt_guard(const char *s,size_t n,const atomic_bool *cancelled,const char **detail){
    char *normalized=malloc(n+1U);
    if(!normalized){*detail="internal server error";return 500;}
    size_t used=0;
    for(size_t i=0;i<n;i++){
        if(s[i]=='\r'){normalized[used++]='\n';if(i+1U<n&&s[i+1U]=='\n')i++;}
        else normalized[used++]=s[i];
    }
    size_t at=0,len=0,cues=0,parts=0;int status=501;
    while(at<=used){
        if(!alive(cancelled))break;
        size_t finish=at;
        while(finish<used&&!(finish+1U<used&&normalized[finish]=='\n'&&normalized[finish+1U]=='\n'))finish++;
        size_t cue=cue_length(normalized+at,finish-at);
        if(cue){
            if(cues&&(cues>=50U||len+cue+1U>4000U)){parts++;cues=0;len=0;}
            cues++;len+=cue+1U;
        }
        if(parts>KNOWLEDGE_IMPORT_ROWS){status=400;break;}
        if(finish==used)break;
        at=finish+2U;
    }
    if(cues)parts++;
    free(normalized);
    if(parts>KNOWLEDGE_IMPORT_ROWS||status==400){*detail="invalid input: knowledge import contains more than 2000 items";return 400;}
    return 501;
}
int vr_knowledge_import_validate(const char *boundary,const char *body,size_t length,
                                  const atomic_bool *cancelled,const char **detail){
    if(!detail)return 500;
    *detail="knowledge import requires parser, embedding and persistence parity";
    if(!alive(cancelled)){*detail="knowledge import interrupted";return 503;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){*detail="conflict: V1 knowledge writes disabled";return 409;}
    if(length>VR_KNOWLEDGE_IMPORT_BODY_MAX){*detail="payload too large: knowledge import request exceeds bounded limit";return 413;}
    form f={.format="auto",.format_len=4U,.lang="zh",.lang_len=2U,.cancelled=cancelled};
    int status=vr_multipart_visit_fields(boundary,body,length,VR_KNOWLEDGE_IMPORT_BODY_MAX,cancelled,field,&f);
    if(status!=200){*detail=f.detail?f.detail:status==413?"payload too large: knowledge import headers exceed bound":status==503?"knowledge import interrupted":"invalid input: invalid knowledge import multipart";return status;}
    if(!f.file_present){*detail="invalid input: knowledge import file missing";return 400;}
    const char *format=format_resolve(&f);
    if(!format){*detail="invalid input: knowledge import format must be csv, json, or srt";return 400;}
    const char *data=f.file;size_t n=f.file_len;
    if(n>=3U&&!memcmp(data,"\xef\xbb\xbf",3U)){data+=3U;n-=3U;}
    if(!utf8(data,n)){*detail="invalid input: knowledge import file must be UTF-8";return 400;}
    status=501;
    if(!strcmp(format,"json"))status=json_guard(data,n,cancelled,detail);
    if(!strcmp(format,"srt"))status=srt_guard(data,n,cancelled,detail);
    if(!strcmp(format,"csv")){
        bool nonempty=false;
        for(size_t i=0;i<n;i++)if(data[i]!='\r'&&data[i]!='\n'){nonempty=true;break;}
        if(!nonempty){*detail="invalid input: CSV import has no header";status=400;}
        /* Remaining CSV row shape and source-compatible item processing
         * deferred; do not invoke embedding or report imported rows. */
    }
    if(!alive(cancelled)){*detail="knowledge import interrupted";return 503;}
    return status;
}
