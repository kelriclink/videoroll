#include "videoroll/subtitle_srt_codec.h"
#include "videoroll/crypto.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define INPUT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (32U*1024U*1024U)
#define MAX_NODES 1000000U
#define PARSE_MAX_CUES 100000U
#define WRITE_MAX_CUES 250000U
typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n,cap;} buffer;
typedef struct {uint64_t start,end;span text,secondary;} cue;

static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==409?VR_ERROR_CONFLICT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*r=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v)if(eq(string(key),name))r=v;}
    return r;
}
static bool number(yyjson_val *v,uint64_t *out){
    if(yyjson_is_num(v)){
        if(out&&!yyjson_is_uint(v))return false;
        if(out)*out=yyjson_get_uint(v);
        return true;
    }
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    bool neg=false,decimal=false;uint64_t magnitude=0U;
    if(!s||!n)return false;
    if(s[i]=='-'){neg=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!decimal&&digits){decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');
        if(magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        magnitude=magnitude*10U+d;if(decimal)++fraction;
    }
    if(!digits||(decimal&&(digits>15U||!fraction))||(!decimal&&neg&&magnitude>UINT64_C(9223372036854775808)))return false;
    if(out){if(neg||decimal)return false;*out=magnitude;}
    return true;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *nodes){
    if(++*nodes>MAX_NODES)return false;
    if(yyjson_is_raw(v))return number(v,NULL);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,key,item){if(!qualify(item,depth+1U,nodes))return false;}}
    else{yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,nodes))return false;}}
    return true;
}
static span trim(span s,bool leading){
    size_t first=0U,last_nonwhite=0U;bool found=false;
    if(!s.s)return s;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(!u_isUWhiteSpace(cp)){if(!found)first=(size_t)at;found=true;last_nonwhite=(size_t)i;}
    }
    if(!leading)first=0U;
    return (span){s.s+first,last_nonwhite-first};
}
/* u64::from_str permits one leading '+' and ASCII digits, but no whitespace
 * and checked overflow, including for the exactly-three-byte fraction. */
static bool unsigned_decimal(span s,uint64_t *out){
    size_t i=0U;if(s.n&&s.s[0]=='+')++i;
    if(i==s.n)return false;
    uint64_t n=0U;
    for(;i<s.n;++i){
        unsigned char c=(unsigned char)s.s[i];
        if(c<'0'||c>'9')return false;
        unsigned int d=(unsigned int)(c-'0');
        if(n>(UINT64_MAX-d)/10U)return false;
        n=n*10U+d;
    }
    *out=n;return true;
}
static bool parse_stamp(span raw,uint64_t *out){
    span s=trim(raw,true);size_t dot=s.n;
    while(dot&&s.s[dot-1U]!='.'&&s.s[dot-1U]!=',')--dot;
    if(!dot||s.n-dot!=3U)return false;
    uint64_t millis;
    if(!unsigned_decimal((span){s.s+dot,3U},&millis)||millis>999U)return false;
    size_t time_len=dot-1U,start=0U,n=0U;uint64_t parts[3];
    for(size_t i=0;i<=time_len;++i){
        if(i==time_len||s.s[i]==':'){
            if(n==3U||!unsigned_decimal((span){s.s+start,i-start},&parts[n]))return false;
            ++n;start=i+1U;
        }
    }
    if(n<2U)return false;
    uint64_t h=n==3U?parts[0]:0U,m=parts[n-2U],sec=parts[n-1U];
    if(m>59U||sec>59U||h>UINT64_MAX/UINT64_C(3600000))return false;
    uint64_t ms=h*UINT64_C(3600000),rest=m*60000U+sec*1000U+millis;
    if(ms>UINT64_MAX-rest)return false;
    *out=ms+rest;return true;
}
static span first_word(span s){
    size_t first=0U;bool found=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(u_isUWhiteSpace(cp)){if(found)return (span){s.s+first,(size_t)at-first};}
        else if(!found){first=(size_t)at;found=true;}
    }
    return found?(span){s.s+first,s.n-first}:(span){s.s,0U};
}
static size_t arrow(span row){
    for(size_t i=0;i+3U<=row.n;++i)if(!memcmp(row.s+i,"-->",3U))return i;
    return row.n;
}
static bool append(buffer *b,const char *s,size_t n){
    if(n>OUTPUT_MAX-b->n)return false;
    size_t need=b->n+n;
    if(need>b->cap){
        size_t cap=b->cap?b->cap:256U;
        while(cap<need){if(cap>OUTPUT_MAX/2U){cap=OUTPUT_MAX;break;}cap*=2U;}
        char *p=realloc(b->s,cap);if(!p)return false;b->s=p;b->cap=cap;
    }
    if(n)memcpy(b->s+b->n,s,n);
    b->n=need;return true;
}
static yyjson_mut_val *cue_json(yyjson_mut_doc *d,uint64_t start,uint64_t end,span text){
    yyjson_mut_val *v=yyjson_mut_obj(d);
    if(!v||!yyjson_mut_obj_add_uint(d,v,"start_ms",start)||!yyjson_mut_obj_add_uint(d,v,"end_ms",end)||
       !yyjson_mut_obj_add_strncpy(d,v,"text",text.s,text.n)||!yyjson_mut_obj_add_null(d,v,"secondary_text"))return NULL;
    return v;
}
static int parse_codec(span data,bool imported,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *error){
    /* Normalize CRLF and CR after stripping repeated initial UTF8 BOM. */
    size_t first=0U;
    while(first+3U<=data.n&&!memcmp(data.s+first,"\xef\xbb\xbf",3U))first+=3U;
    char *normalized=malloc(data.n-first+1U);if(!normalized)return fail(error,500,"unable to allocate normalized SRT");
    size_t len=0U,line=0U;
    for(size_t i=first;i<data.n;++i){
        char ch=data.s[i];
        if(ch=='\r'){if(i+1U<data.n&&data.s[i+1U]=='\n')++i;ch='\n';}
        /* Real-world SRT often contains spaces/tabs on separator lines.
         * Leave nonblank text and the literal-split Rust fixture untouched. */
        if(imported&&ch=='\n'){
            if(!trim((span){normalized+line,len-line},false).n)len=line;
            line=len+1U;
        }
        normalized[len++]=ch;
    }
    normalized[len]='\0';
    yyjson_mut_val *arr=yyjson_mut_arr(d);buffer text={0};int status=500;
    if(!arr){status=fail(error,500,"unable to allocate SRT cues");goto done;}
    size_t block_index=0U,pos=0U,count=0U,budget=2U;
    /* str::split("\n\n") is literal and nonoverlapping, including empty
     * block indexes. Rows only trim_end and drop whitespace-only lines. */
    for(;;){
        size_t end=pos;
        while(end<len&&!(end+1U<len&&normalized[end]=='\n'&&normalized[end+1U]=='\n'))++end;
        bool first_row=true,has_timing=false;uint64_t start_ms=0U,end_ms=0U;
        text.n=0U;
        for(size_t rowpos=pos;rowpos<end;){
            size_t rowend=rowpos;while(rowend<end&&normalized[rowend]!='\n')++rowend;
            span row=trim((span){normalized+rowpos,rowend-rowpos},false);
            rowpos=rowend+1U;
            if(!row.n)continue;
            if(first_row){first_row=false;if(row.n>=6U&&!memcmp(row.s,"WEBVTT",6U))break;}
            if(!has_timing){
                size_t at=arrow(row);if(at==row.n)continue;
                if(!parse_stamp((span){row.s,at},&start_ms)){
                    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid cue start in block %zu",block_index);status=400;goto done;
                }
                if(!parse_stamp(first_word((span){row.s+at+3U,row.n-at-3U}),&end_ms)){
                    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid cue end in block %zu",block_index);status=400;goto done;
                }
                if(start_ms>=end_ms){
                    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"nonpositive cue duration in block %zu",block_index);status=400;goto done;
                }
                has_timing=true;
            }else{
                if((text.n&&!append(&text,"\n",1U))||!append(&text,row.s,row.n)){
                    status=fail(error,500,"unable to allocate SRT cue text");goto done;
                }
            }
        }
        if(has_timing&&text.n){
            /* Pure Rust parser has no semantic cue/text limit. Explicit
             * fixture budget holds without silently truncating its result. */
            if(++count>PARSE_MAX_CUES||budget>OUTPUT_MAX-128U||text.n>(OUTPUT_MAX-budget-128U)/6U){
                status=fail(error,503,"parsed SRT projection exceeds qualified bounds");goto done;
            }
            budget+=128U+text.n*6U;
            yyjson_mut_val *v=cue_json(d,start_ms,end_ms,(span){text.s,text.n});
            if(!v||!yyjson_mut_arr_add_val(arr,v)){status=fail(error,500,"unable to allocate SRT cue projection");goto done;}
        }
        if(end==len)break;
        pos=end+2U;++block_index;
    }
    *body=arr;status=200;
done:
    free(normalized);free(text.s);return status;
}
bool vr_subtitle_parse_srt(const char *raw,size_t length,char **cues,size_t *cue_bytes,vr_error *error){
    *cues=NULL;*cue_bytes=0;
    if(length>OUTPUT_MAX){fail(error,400,"render SRT too large");return false;}
    for(int32_t i=0;i<(int32_t)length;){
        UChar32 cp;U8_NEXT((const uint8_t*)raw,i,(int32_t)length,cp);
        if(cp<0){fail(error,400,"render SRT is not UTF-8");return false;}
    }
    yyjson_mut_doc *out=yyjson_mut_doc_new(NULL);
    if(!out){fail(error,500,"unable to allocate SRT cues");return false;}
    yyjson_mut_val *body=NULL;
    if(parse_codec((span){raw,length},true,out,&body,error)==200){
        yyjson_mut_doc_set_root(out,body);
        *cues=yyjson_mut_write(out,0,cue_bytes);
        if(!*cues)fail(error,500,"unable to encode SRT cues");
    }
    yyjson_mut_doc_free(out);
    return *cues!=NULL;
}

static bool optional(yyjson_val *v){return !v||yyjson_is_null(v);}
static bool typed_cue(yyjson_val *row,cue *c){
    if(!yyjson_is_obj(row)||!number(last(row,"start_ms"),&c->start)||!number(last(row,"end_ms"),&c->end))return false;
    yyjson_val *sec=last(row,"secondary_text"),*confidence=last(row,"confidence");
    c->text=string(last(row,"text"));c->secondary=string(sec);
    return c->text.s&&(optional(sec)||c->secondary.s)&&(optional(confidence)||number(confidence,NULL));
}
static int format_stamp(char *dest,size_t n,uint64_t ms){
    uint64_t sec=ms/1000U;
    return snprintf(dest,n,"%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ",%03" PRIu64,sec/3600U,(sec/60U)%60U,sec%60U,ms%1000U);
}
static int write_codec(yyjson_val *rows,bool primary_only,yyjson_mut_doc *d,yyjson_mut_val **body,vr_error *error){
    if(!yyjson_is_arr(rows))return primary_only?fail(error,409,"YouDub requires the canonical translated subtitle timeline"):
        fail(error,503,"synthetic typed cue array outside qualified bounds");
    size_t n=yyjson_arr_size(rows);
    if(primary_only&&!n)return fail(error,409,"translated subtitle timeline is empty");
    if(n>WRITE_MAX_CUES)return primary_only?fail(error,503,"synthetic canonical timeline outside qualified cue bounds"):
        fail(error,400,"too many subtitle cues");
    cue *cues=calloc(n?n:1U,sizeof(*cues));buffer out={0};int status=503;
    if(!cues)return fail(error,500,"unable to allocate typed SRT cues");
    yyjson_val *row;size_t i,size;
    yyjson_arr_foreach(rows,i,size,row){
        /* The canonical adapter accepts typed object cues. Serde can also
         * deserialize sequence-shaped structs; hold that unqualified shape. */
        if(primary_only&&yyjson_is_arr(row)){status=fail(error,503,"synthetic canonical sequence cue outside qualified shape");goto done;}
        if(!typed_cue(row,&cues[i])){
            status=primary_only?fail(error,409,"YouDub requires the canonical translated subtitle timeline"):
                fail(error,503,"synthetic typed cue outside qualified bounds");
            goto done;
        }
        /* Validate optional secondary text's type before dropping its value,
         * exactly as the original typed translated_tts_srt adapter does. */
        if(primary_only)cues[i].secondary=(span){NULL,0U};
    }
    /* Exact writer validation occurs on all raw primary text before any
     * output; no order/overlap or secondary length validation here. */
    for(i=0;i<n;++i){
        if(cues[i].start>=cues[i].end){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid timing for cue %zu",i);status=400;goto done;}
        if(cues[i].text.n>20000U){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"cue %zu too long",i);status=400;goto done;}
    }
    size_t budget=2U;
    for(i=0;i<n;++i){
        cues[i].text=trim(cues[i].text,true);cues[i].secondary=trim(cues[i].secondary,true);
        if(budget>OUTPUT_MAX-128U||cues[i].text.n>(OUTPUT_MAX-budget-128U)/6U)goto too_large;
        budget+=128U+cues[i].text.n*6U;
        if(cues[i].secondary.n>(OUTPUT_MAX-budget)/6U)goto too_large;
        budget+=cues[i].secondary.n*6U;
    }
    for(i=0;i<n;++i){
        char a[64],b[64],line[160];
        int na=format_stamp(a,sizeof(a),cues[i].start),nb=format_stamp(b,sizeof(b),cues[i].end);
        if(na<0||nb<0||(size_t)na>=sizeof(a)||(size_t)nb>=sizeof(b))goto alloc_error;
        int len=snprintf(line,sizeof(line),"%zu\n%s --> %s\n",i+1U,a,b);
        if(len<0||(size_t)len>=sizeof(line)||!append(&out,line,(size_t)len)||!append(&out,cues[i].text.s,cues[i].text.n))goto alloc_error;
        if(cues[i].secondary.n&&(!append(&out,"\n",1U)||!append(&out,cues[i].secondary.s,cues[i].secondary.n)))goto alloc_error;
        if(!append(&out,"\n\n",2U))goto alloc_error;
    }
    *body=yyjson_mut_strncpy(d,out.s?out.s:"",out.n);
    if(!*body)goto alloc_error;
    status=200;goto done;
too_large:
    status=fail(error,503,"SRT writer projection exceeds qualified bounds");goto done;
alloc_error:
    status=fail(error,500,"unable to allocate SRT output");
done:
    free(cues);free(out.s);return status;
}
bool vr_subtitle_write_srt(yyjson_val *rows,char **srt,size_t *length,vr_error *error){
    *srt=NULL;*length=0;
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);
    if(!doc){fail(error,500,"unable to allocate SRT document");return false;}
    yyjson_mut_val *body=NULL;
    if(write_codec(rows,false,doc,&body,error)==200){
        size_t n=yyjson_mut_get_len(body);
        *srt=malloc(n+1U);
        if(*srt){memcpy(*srt,yyjson_mut_get_str(body),n+1U);*length=n;}
        else fail(error,500,"unable to copy SRT output");
    }
    yyjson_mut_doc_free(doc);
    return *srt!=NULL;
}

int vr_subtitle_srt_codec(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic SRT input exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"synthetic SRT JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(doc);span op=string(last(root,"op"));
    size_t nodes=0U;int status=503;
    yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&nodes)){status=fail(error,503,"synthetic SRT Value outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=fail(error,500,"unable to allocate SRT projection");goto done;}
    if(eq(op,"parse")){
        span data=string(last(root,"text"));
        if(!data.s){status=fail(error,503,"synthetic SRT text required");goto done;}
        status=parse_codec(data,false,out,&body,error);
    }else if(eq(op,"write"))status=write_codec(last(root,"cues"),false,out,&body,error);
    else if(eq(op,"tts_snapshot")){
        /* Synthetic canonical marker text only. Never access real snapshot
         * files, media, pins, assets, model or dubbing runtime. */
        yyjson_mut_val *srt=NULL;
        status=write_codec(last(last(root,"snapshot"),"translated"),true,out,&srt,error);
        if(status!=200)goto done;
        const char *text=yyjson_mut_get_str(srt);size_t n=yyjson_mut_get_len(srt);
        unsigned char digest[32];char hex[65];
        static const char digits[]="0123456789abcdef";
        if(!text||!vr_crypto_sha256((const unsigned char*)text,n,digest)){
            status=fail(error,500,"unable to hash synthetic canonical marker");goto done;
        }
        for(size_t i=0U;i<32U;++i){
            hex[2U*i]=digits[digest[i]>>4U];hex[2U*i+1U]=digits[digest[i]&15U];
        }
        hex[64]='\0';
        body=yyjson_mut_obj(out);
        if(!body||!yyjson_mut_obj_add_val(out,body,"srt",srt)||!yyjson_mut_obj_add_strcpy(out,body,"sha256",hex)){
            status=fail(error,500,"unable to allocate synthetic canonical marker projection");goto done;
        }
    }
    else status=fail(error,503,"synthetic SRT operation outside qualified bounds");
    if(status!=200)goto done;
    yyjson_mut_doc_set_root(out,body);size_t bytes=0U;
    *response=yyjson_mut_write(out,0U,&bytes);
    if(!*response){status=fail(error,500,"unable to encode SRT projection");goto done;}
    if(bytes>OUTPUT_MAX){free(*response);*response=NULL;status=fail(error,503,"SRT projection exceeds qualified bounds");goto done;}
    vr_error_clear(error);
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
