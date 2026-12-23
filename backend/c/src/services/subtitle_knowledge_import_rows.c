#include "videoroll/subtitle_knowledge_import_rows.h"
#include "videoroll/subtitle_knowledge_import_validate.h"
#include "videoroll/dictionary_import_core.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define ROW_LIMIT 2000U
#define ROW_JSON_MAX (32U*1024U*1024U)
typedef struct {const char *s;size_t n;} span;
typedef struct {yyjson_mut_doc *doc;yyjson_mut_val *array;size_t count,charge;const atomic_bool *cancelled;const char *detail;} output;
static bool alive(const atomic_bool *cancelled){return !cancelled||!atomic_load(cancelled);}
static bool utf8(const char *s,size_t n){
    if(!s||n>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
static span trimmed(span v){
    size_t begin=0,len=0;
    if(!vr_management_trim_unicode_space(v.s,v.n,&begin,&len))return (span){"",0};
    return (span){v.s+begin,len};
}
static bool equal(span a,span b){return a.n==b.n&&!memcmp(a.s,b.s,a.n);}
static size_t encoded_size(span v){
    size_t n=0U;
    for(size_t i=0;i<v.n;i++){
        unsigned char c=(unsigned char)v.s[i];
        n+=c<32U?6U:(c=='"'||c=='\\')?2U:1U;
    }
    return n+2U;
}
static bool charge(output *o,size_t n){
    if(n>ROW_JSON_MAX-o->charge){o->detail="knowledge import rows exceed output bound";return false;}
    o->charge+=n;return true;
}
static bool count_row(output *o){
    if(o->count>=ROW_LIMIT){o->detail="invalid input: knowledge import contains more than 2000 items";return false;}
    ++o->count;return true;
}
typedef struct {
    output *out;
    vr_csv_field_view *headers;
    size_t header_count;
} csv_context;
static int put_text(output *o,yyjson_mut_val *obj,span k,span v){
    if(!charge(o,encoded_size(k)+encoded_size(v)+32U))return 503;
    yyjson_mut_val *key=yyjson_mut_strncpy(o->doc,k.s,k.n),*val=yyjson_mut_strncpy(o->doc,v.s,v.n);
    return key&&val&&yyjson_mut_obj_put(obj,key,val)?200:500;
}
static int csv_visit(void *opaque,const vr_csv_field_view *fields,size_t count,size_t record_index){
    csv_context *c=opaque;output *o=c->out;
    if(!alive(o->cancelled))return 503;
    if(record_index==0U){
        c->header_count=count;
        if(!o->doc)return 200;
        c->headers=calloc(count,sizeof(*c->headers));if(!c->headers)return 500;
        for(size_t i=0;i<count;i++){
            span t=trimmed((span){fields[i].data,fields[i].length});
            char *copy=malloc(t.n+1U);if(!copy)return 500;
            memcpy(copy,t.s,t.n);copy[t.n]='\0';c->headers[i]=(vr_csv_field_view){copy,t.n};
        }
        return 200;
    }
    if(count!=c->header_count){o->detail="invalid input: invalid CSV row";return 400;}
    if(!count_row(o))return 400;
    if(!o->doc)return 200;
    yyjson_mut_val *row=yyjson_mut_obj(o->doc);
    if(!row)return 500;
    span aliases={"",0};
    for(size_t i=0;i<count;i++){
        span k={c->headers[i].data,c->headers[i].length},v=trimmed((span){fields[i].data,fields[i].length});
        if(!k.n)continue;
        if(equal(k,(span){"aliases",7U})){aliases=v;continue;}
        int rc=put_text(o,row,k,v);if(rc!=200)return rc;
    }
    yyjson_mut_val *array=yyjson_mut_arr(o->doc);
    if(!array)return 500;
    size_t at=0;
    while(at<=aliases.n){
        size_t end=at;while(end<aliases.n&&aliases.s[end]!='|'&&aliases.s[end]!=';')end++;
        span v=trimmed((span){aliases.s+at,end-at});
        if(v.n){
            if(!charge(o,encoded_size(v)+16U))return 503;
            yyjson_mut_val *item=yyjson_mut_strncpy(o->doc,v.s,v.n);
            if(!item||!yyjson_mut_arr_append(array,item))return 500;
        }
        if(end==aliases.n)break;
        at=end+1U;
    }
    if(!yyjson_mut_obj_add_val(o->doc,row,"aliases",array)||!yyjson_mut_arr_append(o->array,row))return 500;
    return 200;
}
static int csv_rows(output *o,const char *s,size_t n){
    csv_context c={.out=o};
    int status=vr_csv_visit_records(s,n,o->cancelled,csv_visit,&c);
    if(status==200&&c.header_count==0U){o->detail="invalid input: CSV import has no header";status=400;}
    if(c.headers){for(size_t i=0;i<c.header_count;i++)free((void*)c.headers[i].data);free(c.headers);}
    return status;
}
static bool numeric(const char *s,size_t n){
    if(!n)return false;
    for(size_t i=0;i<n;i++)if(s[i]<'0'||s[i]>'9')return false;
    return true;
}
static bool arrow(const char *s,size_t n){
    for(size_t i=0;i+3U<=n;i++)if(!memcmp(s+i,"-->",3U))return true;
    return false;
}
/* Write a cue with spaces between remaining trimmed nonempty lines. NULL
 * output only counts bytes; sizes are exactly Rust UTF-8 bytes. */
static size_t cue_text(const char *s,size_t n,char *out){
    size_t at=0,bytes=0,lines=0;bool first=true,maybe_timestamp=true;
    while(at<=n){
        const char *end=memchr(s+at,'\n',n-at);
        size_t finish=end?(size_t)(end-s):n;
        span v=trimmed((span){s+at,finish-at});
        if(v.n){
            if(first&&numeric(v.s,v.n)){first=false;}
            else if(maybe_timestamp&&arrow(v.s,v.n)){first=false;maybe_timestamp=false;}
            else {
                first=false;maybe_timestamp=false;
                if(lines){if(out)out[bytes]=' ';bytes++;}
                if(out)memcpy(out+bytes,v.s,v.n);
                bytes+=v.n;lines++;
            }
        }
        if(!end)break;
        at=finish+1U;
    }
    return bytes;
}
static int srt_emit(output *o,span basename,span lang,span domain,const char *chunk,size_t size){
    if(!count_row(o))return 400;
    if(!o->doc)return 200;
    char suffix[48];int n=snprintf(suffix,sizeof(suffix)," · part %zu",o->count);
    if(n<0||(size_t)n>=sizeof(suffix))return 500;
    if(!charge(o,encoded_size(basename)+(size_t)n+encoded_size(lang)+encoded_size(domain)+encoded_size((span){chunk,size})+256U))return 503;
    char *title=malloc(basename.n+(size_t)n+1U);if(!title)return 500;
    memcpy(title,basename.s,basename.n);memcpy(title+basename.n,suffix,(size_t)n+1U);
    yyjson_mut_val *row=yyjson_mut_obj(o->doc);
    bool okay=row&&yyjson_mut_obj_add_str(o->doc,row,"item_type","document")&&
        yyjson_mut_obj_add_val(o->doc,row,"target_lang",yyjson_mut_strncpy(o->doc,lang.s,lang.n))&&
        yyjson_mut_obj_add_val(o->doc,row,"domain",yyjson_mut_strncpy(o->doc,domain.s,domain.n))&&
        yyjson_mut_obj_add_val(o->doc,row,"title",yyjson_mut_strncpy(o->doc,title,basename.n+(size_t)n))&&
        yyjson_mut_obj_add_val(o->doc,row,"content",yyjson_mut_strncpy(o->doc,chunk,size))&&
        yyjson_mut_obj_add_str(o->doc,row,"created_by","bulk:srt")&&yyjson_mut_arr_append(o->array,row);
    free(title);return okay?200:500;
}
static int srt_rows(output *o,const char *s,size_t n,const char *filename,span lang,span domain){
    char *normalized=malloc(n+1U),*cue=o->doc?malloc(n+1U):NULL,*chunk=o->doc?malloc(n+1U):NULL;
    int status=500;
    if(!normalized||(o->doc&&(!cue||!chunk)))goto done;
    size_t used=0;
    for(size_t i=0;i<n;i++){
        if(s[i]=='\r'){normalized[used++]='\n';if(i+1U<n&&s[i+1U]=='\n')i++;}
        else normalized[used++]=s[i];
    }
    const char *base=filename;
    for(const char *p=filename;*p;p++)if(*p=='/'||*p=='\\')base=p+1U;
    if(!*base)base="subtitle.srt";
    span basename={base,strlen(base)};
    size_t at=0,len=0,cues=0,chunk_used=0;
    status=200;
    while(at<=used){
        if(!alive(o->cancelled)){status=503;goto done;}
        size_t finish=at;
        while(finish<used&&!(finish+1U<used&&normalized[finish]=='\n'&&normalized[finish+1U]=='\n'))finish++;
        size_t size=cue_text(normalized+at,finish-at,cue);
        if(size){
            if(cues&&(cues>=50U||len+size+1U>4000U)){
                status=srt_emit(o,basename,lang,domain,chunk,chunk_used);
                if(status!=200)goto done;
                cues=0;len=0;chunk_used=0;
            }
            if(o->doc){
                if(cues)chunk[chunk_used++]='\n';
                memcpy(chunk+chunk_used,cue,size);chunk_used+=size;
            }
            cues++;len+=size+1U;
        }
        if(finish==used)break;
        at=finish+2U;
    }
    if(cues)status=srt_emit(o,basename,lang,domain,chunk,chunk_used);
done:
    free(normalized);free(cue);free(chunk);return status;
}
int vr_knowledge_import_rows(const char *format,const char *filename,const char *raw,size_t length,
                              const char *lang,size_t lang_len,const char *domain,size_t domain_len,
                              const atomic_bool *cancelled,char **rows_json,size_t *count,const char **detail){
    if(rows_json)*rows_json=NULL;
    if(count)*count=0U;
    if(!detail)return 500;
    *detail="internal server error";
    if(!format||!filename||!raw||!lang||!domain)return 500;
    if(length>VR_KNOWLEDGE_IMPORT_FILE_MAX){*detail="invalid input: knowledge import file exceeds 5 MiB";return 400;}
    if(length>=3U&&!memcmp(raw,"\xef\xbb\xbf",3U)){raw+=3U;length-=3U;}
    if(!utf8(raw,length)){*detail="invalid input: knowledge import file must be UTF-8";return 400;}
    if(!alive(cancelled)){*detail="knowledge import interrupted";return 503;}
    output out={.cancelled=cancelled,.detail="internal server error"};
    int status=500;
    if(rows_json){
        out.doc=yyjson_mut_doc_new(NULL);out.array=out.doc?yyjson_mut_arr(out.doc):NULL;
        if(!out.array)goto done;
        yyjson_mut_doc_set_root(out.doc,out.array);
    }
    if(!strcmp(format,"csv"))status=csv_rows(&out,raw,length);
    else if(!strcmp(format,"srt"))status=srt_rows(&out,raw,length,filename,(span){lang,lang_len},(span){domain,domain_len});
    else {*detail="invalid input: knowledge import format must be csv or srt";status=400;goto done;}
    if(status==200&&rows_json){
        size_t n=0;
        *rows_json=yyjson_mut_write(out.doc,0,&n);
        if(!*rows_json||n>ROW_JSON_MAX){free(*rows_json);*rows_json=NULL;out.detail="knowledge import rows exceed output bound";status=503;}
    }
    if(!alive(cancelled)){free(rows_json?*rows_json:NULL);if(rows_json)*rows_json=NULL;out.detail="knowledge import interrupted";status=503;}
    *detail=out.detail;
    if(status==200&&count)*count=out.count;
done:
    yyjson_mut_doc_free(out.doc);return status;
}
