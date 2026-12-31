#include "videoroll/subtitle_ass_layout.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define INPUT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (32U*1024U*1024U)
#define MAX_NODES 1000000U
#define MAX_CUES 250000U
#define WIDTH_PROBE_MAX 100000U
typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n,cap;} buffer;
typedef struct {uint64_t start,end;span text,secondary;} cue;
typedef struct {buffer text;size_t count;const char *tag;} lines;
static int fail(vr_error *e,int status,const char *detail){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);return status;
}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool eq(span s,const char *b){size_t n=strlen(b);return s.s&&s.n==n&&!memcmp(s.s,b,n);}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*r=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v)if(eq(string(key),name))r=v;}
    return r;
}
static bool number(yyjson_val *v,uint64_t *out){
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
static bool u32(yyjson_val *v,uint32_t *out){
    uint64_t x;if(!number(v,&x)||x>UINT32_MAX)return false;
    *out=(uint32_t)x;return true;
}
static bool optional(yyjson_val *v){return !v||yyjson_is_null(v);}
static bool typed_cue(yyjson_val *row,cue *c){
    if(!yyjson_is_obj(row)||!number(last(row,"start_ms"),&c->start)||!number(last(row,"end_ms"),&c->end))return false;
    yyjson_val *s=last(row,"secondary_text"),*confidence=last(row,"confidence");
    c->text=string(last(row,"text"));c->secondary=string(s);
    return c->text.s&&(optional(s)||c->secondary.s)&&(optional(confidence)||number(confidence,NULL));
}
/* Exact Rust Unicode White_Space, not locale-sensitive. */
static bool white(UChar32 c){
    return (c>=0x09&&c<=0x0d)||c==0x20||c==0x85||c==0xa0||c==0x1680||
        (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static span trim(span s,bool leading){
    if(!s.s)return s;
    size_t a=0U,b=0U;bool found=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(!white(cp)){if(!found)a=(size_t)at;found=true;b=(size_t)i;}
    }
    if(!leading)a=0U;
    return (span){s.s+a,b-a};
}
/* Qualified common subtitle alphabet, exhaustively compared against the
 * pinned original ICU4X width helper in the offline fixture. Explicit hold
 * other property domains, and do not silently accept a different ICU data
 * version. White_Space is independently specified above. */
static bool supported(UChar32 c){
    return (c>=0&&c<=0x7f)||white(c)||(c>=0xa0&&c<=0x17f)||(c>=0x370&&c<=0x4ff)||
        (c>=0x3000&&c<=0x30ff)||(c>=0x3400&&c<=0x4dbf)||(c>=0x4e00&&c<=0x9fff)||
        (c>=0xff01&&c<=0xff5e);
}
static bool icu_version(void){
    UVersionInfo v;u_getUnicodeVersion(v);return v[0]==16U&&v[1]==0U;
}
static unsigned int width100(UChar32 c){
    if(white(c))return 28U;
    int32_t eaw=u_getIntPropertyValue(c,UCHAR_EAST_ASIAN_WIDTH);
    if(eaw==U_EA_WIDE||eaw==U_EA_FULLWIDTH)return 90U;
    if(c<=0x7f){
        if(c&&strchr("ilI.,'`!|:;",(int)c))return 30U;
        if(c&&strchr("MW@#%&",(int)c))return 84U;
        return 56U;
    }
    return (U_GET_GC_MASK(c)&U_GC_P_MASK)?42U:68U;
}
static double width(UChar32 c){
    switch(width100(c)){
        case 28U:return 0.28;case 90U:return 0.9;case 30U:return 0.3;case 84U:return 0.84;
        case 56U:return 0.56;case 42U:return 0.42;default:return 0.68;
    }
}
static bool qualify_text(span s){
    for(int32_t i=0;i<(int32_t)s.n;){UChar32 cp;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);if(!supported(cp))return false;}
    return true;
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
static bool literal(buffer *b,const char *s){return append(b,s,strlen(s));}
static bool escape(buffer *b,span s){
    size_t start=0U;
    for(size_t i=0;i<s.n;++i){
        const char *replace=NULL;
        if(s.s[i]=='\\')replace="／";
        else if(s.s[i]=='{')replace="（";
        else if(s.s[i]=='}')replace="）";
        else if(s.s[i]=='\n'||s.s[i]=='\r')replace="\\N";
        if(replace){
            if(!append(b,s.s+start,i-start)||!literal(b,replace))return false;
            if(s.s[i]=='\r'&&i+1U<s.n&&s.s[i+1U]=='\n')++i;
            start=i+1U;
        }
    }
    return append(b,s.s+start,s.n-start);
}
static bool emit_line(lines *out,buffer *current,bool trim_end){
    span s={current->s,current->n};
    if(trim_end)s=trim(s,false);
    if((out->count&&!literal(&out->text,"\\N"))||(out->tag&&!literal(&out->text,out->tag))||!escape(&out->text,s))return false;
    ++out->count;current->n=0U;return true;
}
/* Remove CR before splitting LF, tokenize by exact whitespace runs, then
 * preserve Rust f64 sum/order and split oversized tokens at scalar edges. */
static bool wrap(span input,double limit,lines *out){
    if(!input.s||!input.n)return true;
    char *raw=malloc(input.n);if(!raw)return false;
    size_t raw_n=0U;for(size_t i=0;i<input.n;++i)if(input.s[i]!='\r')raw[raw_n++]=input.s[i];
    buffer current={0};bool ok=false;
    for(size_t pos=0U;pos<raw_n;){
        size_t end=pos;while(end<raw_n&&raw[end]!='\n')++end;
        span row=trim((span){raw+pos,end-pos},true);
        double units=0.0;current.n=0U;
        for(int32_t i=0;i<(int32_t)row.n;){
            int32_t start=i;UChar32 c;U8_NEXT((const uint8_t*)row.s,i,(int32_t)row.n,c);
            bool space=white(c);double text_width=width(c);
            while(i<(int32_t)row.n){
                int32_t next=i;UChar32 cp;U8_NEXT((const uint8_t*)row.s,next,(int32_t)row.n,cp);
                if(white(cp)!=space)break;
                i=next;text_width+=width(cp);
            }
            if(space){
                if(!current.n||current.s[current.n-1U]==' ')continue;
                if(units+0.28<=limit){if(!literal(&current," "))goto done;units+=0.28;}
                else {if(!emit_line(out,&current,true))goto done;units=0.0;}
                continue;
            }
            span token={row.s+start,(size_t)(i-start)};
            if(current.n&&units+text_width<=limit){
                if(!append(&current,token.s,token.n))goto done;
                units+=text_width;continue;
            }
            if(current.n){if(!emit_line(out,&current,true))goto done;units=0.0;}
            if(text_width<=limit){
                if(!append(&current,token.s,token.n))goto done;
                units=text_width;continue;
            }
            for(int32_t j=0;j<(int32_t)token.n;){
                int32_t at=j;UChar32 cp;U8_NEXT((const uint8_t*)token.s,j,(int32_t)token.n,cp);
                double w=width(cp);
                if(current.n&&units+w>limit){if(!emit_line(out,&current,false))goto done;units=0.0;}
                if(!append(&current,token.s+at,(size_t)(j-at)))goto done;
                units+=w;
            }
        }
        if(current.n&&trim((span){current.s,current.n},true).n&&!emit_line(out,&current,true))goto done;
        pos=end+1U;
    }
    ok=true;
done:
    free(raw);free(current.s);return ok;
}
static uint32_t max32(uint32_t a,uint32_t b){return a>b?a:b;}
static uint32_t round_even(double x){
    double f=floor(x);uint32_t n=(uint32_t)f;
    double d=x-f;return n+(uint32_t)(d>0.5||(d==0.5&&n%2U!=0U));
}
static double limit(uint32_t w,uint32_t margin,uint32_t size){
    uint32_t available=w>2U*margin?w-2U*margin:0U;
    double x=(double)available/(double)size;return x>10.0?x:10.0;
}
static uint64_t ass_centis(uint64_t ms){
    uint64_t whole=ms/10U,rem=ms%10U;
    return whole+(uint64_t)(rem>5U||(rem==5U&&whole%2U!=0U));
}
static bool format_ass(char *s,size_t n,uint64_t ms){
    uint64_t centis=ass_centis(ms),sec=centis/100U;
    int len=snprintf(s,n,"%" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%02" PRIu64,sec/3600U,(sec/60U)%60U,sec%60U,centis%100U);
    return len>=0&&(size_t)len<n;
}
static uint32_t outline_size(uint32_t size){return max32(1U,round_even((double)size*0.035));}
static bool style(buffer *b,const char *name,uint32_t size,uint32_t mx,uint32_t mv){
    char text[384];uint32_t outline=outline_size(size);
    int n=snprintf(text,sizeof(text),"Style: %s,Noto Sans CJK SC,%" PRIu32 ",&H00FFFFFF,&H000000FF,&H00000000,&H64000000,0,0,0,0,100,100,0,0,1,%" PRIu32 ",0,2,%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",1\n",name,size,outline,mx,mx,mv);
    return n>=0&&(size_t)n<sizeof(text)&&append(b,text,(size_t)n);
}
static int compose(const cue *cues,size_t n,bool bilingual,uint32_t width_px,uint32_t height,
                   uint32_t primary_percent,uint32_t secondary_percent,bool overlay_band,buffer *out,vr_error *error){
    buffer result={0};
    size_t i;
    for(i=0;i<n;++i){
        if(cues[i].start>=cues[i].end){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid timing for cue %zu",i);return 400;}
        if(cues[i].text.n>20000U){vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"cue %zu too long",i);return 400;}
    }
    if(primary_percent<25U||primary_percent>300U||secondary_percent<25U||secondary_percent>300U)
        return fail(error,400,"invalid subtitle font scale");
    if(width_px>16384U||height>16384U)return fail(error,400,"invalid ASS canvas dimensions");
    uint32_t w=max32(width_px,320U),h=max32(height,320U);bool portrait=h>w;
    uint32_t mx=max32(36U,round_even((double)w*(portrait?0.055:0.052)));
    uint32_t mv=max32(48U,round_even((double)h*(portrait?0.06:0.055)));
    uint32_t base=max32(32U,round_even((double)(w<h?w:h)*(portrait?0.052:0.054)));
    uint32_t primary=max32(12U,round_even((double)base*((double)primary_percent/100.0)));
    uint32_t secondary=max32(10U,round_even((double)max32(22U,round_even((double)base*0.68))*((double)secondary_percent/100.0)));
    /* Only our own bottom-aligned, escaped styles are eligible. Compute the
     * same per-line extents as Rust while wrapping, without reparsing ASS. */
    const double main_line=primary*1.22+2.0*outline_size(primary);
    const double aux_line=secondary*1.22+2.0*outline_size(secondary);
    double required=0.0;
    overlay_band=overlay_band && w==width_px && h==height;
    char header[1024];
    int len=snprintf(header,sizeof(header),"[Script Info]\nScriptType: v4.00+\nPlayResX: %" PRIu32 "\nPlayResY: %" PRIu32 "\nWrapStyle: 2\nScaledBorderAndShadow: yes\n\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n",w,h);
    if(len<0||(size_t)len>=sizeof(header)||!append(&result,header,(size_t)len)||
       !style(&result,"Default",primary,mx,mv)||(bilingual&&!style(&result,"Secondary",secondary,mx,mv))||
       !literal(&result,"\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"))goto alloc_error;
    for(i=0;i<n;++i){
        lines aux={.tag="{\\rSecondary}"},main={0};
        bool okay=!bilingual||wrap(cues[i].secondary,limit(w,mx,secondary),&aux);
        main.tag=aux.count?"{\\rDefault}":NULL;
        if(okay)okay=wrap(cues[i].text,limit(w,mx,primary),&main);
        if(okay&&(main.count||aux.count)){
            /* libass can stack overlapping events above the computed band. */
            if(i && cues[i].start<cues[i-1U].end)overlay_band=false;
            if(overlay_band){
                double lines_height=0.0;
                for(size_t j=0;j<main.count;++j)lines_height+=main_line;
                for(size_t j=0;j<aux.count;++j)lines_height+=aux_line;
                required=fmax(required,lines_height+mv+32.0);
            }
            char a[64],b[64],line[160];
            okay=format_ass(a,sizeof(a),cues[i].start)&&format_ass(b,sizeof(b),cues[i].end);
            if(okay){
                int k=snprintf(line,sizeof(line),"Dialogue: 0,%s,%s,Default,,0,0,0,,",a,b);
                okay=k>=0&&(size_t)k<sizeof(line)&&append(&result,line,(size_t)k)&&append(&result,main.text.s,main.text.n)&&
                    (!(main.count&&aux.count)||literal(&result,"\\N"))&&append(&result,aux.text.s,aux.text.n)&&literal(&result,"\n");
            }
        }
        free(aux.text.s);free(main.text.s);if(!okay)goto alloc_error;
    }
    if(overlay_band && required+1.0<h){
        uint32_t lower=(uint32_t)fmin(192.0,fmax(96.0,round(h*0.12)));
        uint32_t band=max32(lower,(uint32_t)(required+1.0));
        band+=band%2U;
        if(band<h*0.85){
            /* Only PlayResY changes. Margins and styles use the original canvas. */
            const char *start=strstr(header,"PlayResY: ")+strlen("PlayResY: ");
            size_t offset=(size_t)(start-header),old=strcspn(start,"\n");
            char digits[16];int written=snprintf(digits,sizeof(digits),"%" PRIu32,band);
            if(written<1 || (size_t)written>old)goto alloc_error;
            size_t len_new=(size_t)written;
            memcpy(result.s+offset,digits,len_new);
            memmove(result.s+offset+len_new,result.s+offset+old,result.n-offset-old);
            result.n-=old-len_new;
        }
    }
    *out=result;
    return 200;
alloc_error:
    free(result.s);
    return fail(error,500,"unable to allocate bounded ASS layout");
}

static bool cues_ass(yyjson_val *rows,bool bilingual,bool require_event,const uint32_t dimensions[2],
    uint32_t primary,uint32_t secondary,bool overlay_band,char **script,size_t *bytes,vr_error *error){
    size_t n=yyjson_arr_size(rows),i,count;
    yyjson_val *row;
    cue *cues=NULL;
    buffer result={0};
    bool okay=false,visible=false;
    if(!yyjson_is_arr(rows)||n>MAX_CUES)goto invalid;
    cues=calloc(n?n:1U,sizeof(*cues));
    if(!cues){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"cannot allocate display cues");goto done;}
    /* Borrow yyjson's validated UTF-8 slices. Ignore unrelated metadata and
     * confidence values when computing widths. No JSON round trip per cue. */
    yyjson_arr_foreach(rows,i,count,row){
        yyjson_val *a=last(row,"start_ms"),*b=last(row,"end_ms"),*aux=last(row,"secondary_text");
        span text=string(last(row,"text")),second=string(aux);
        yyjson_val *confidence=last(row,"confidence");
        if(!yyjson_is_uint(a)||!yyjson_is_uint(b)||!text.s||(!optional(aux)&&!second.s)||
           (!optional(confidence)&&!yyjson_is_num(confidence))||
           memchr(text.s,0,text.n)||(second.s&&memchr(second.s,0,second.n)))goto invalid;
        cues[i]=(cue){yyjson_get_uint(a),yyjson_get_uint(b),text,second};
        if(require_event&&!visible&&ass_centis(cues[i].start)<ass_centis(cues[i].end)&&trim(text,true).n)
            visible=true;
    }
    /* Only the SRT fallback requires actual dialogue. Snapshot exports can
     * legitimately represent a no-speech result. */
    if(require_event&&!visible){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"SRT has no visible subtitle events");goto done;
    }
    if(compose(cues,n,bilingual,dimensions[0],dimensions[1],primary,secondary,overlay_band,&result,error)!=200)goto done;
    *script=result.s;*bytes=result.n;okay=true;goto done;
invalid:
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"render display snapshot invalid");
done:
    free(cues);return okay;
}

bool vr_subtitle_snapshot_ass(const char *data,size_t length,const char *raw_sha,const uint32_t dimensions[2],
    uint32_t primary,uint32_t secondary,bool overlay_band,char **script,size_t *bytes,vr_error *error){
    *script=NULL;*bytes=0;
    yyjson_doc *doc=length<=OUTPUT_MAX?yyjson_read(data,length,0):NULL;
    yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL;
    yyjson_val *source=last(root,"source_video_sha256");
    bool okay=false;
    if(source&&!eq(string(source),raw_sha))
        vr_error_set(error,VR_ERROR_CONFLICT,"render snapshot source has changed");
    else okay=cues_ass(last(root,"render_display"),yyjson_is_true(last(root,"render_bilingual")),false,
        dimensions,primary,secondary,overlay_band,script,bytes,error);
    yyjson_doc_free(doc);return okay;
}

bool vr_subtitle_cues_ass(const char *data,size_t length,const uint32_t dimensions[2],
    uint32_t primary,uint32_t secondary,bool overlay_band,char **script,size_t *bytes,vr_error *error){
    *script=NULL;*bytes=0;
    yyjson_doc *doc=length<=OUTPUT_MAX?yyjson_read(data,length,0):NULL;
    bool okay=cues_ass(doc?yyjson_doc_get_root(doc):NULL,false,true,dimensions,primary,secondary,
        overlay_band,script,bytes,error);
    yyjson_doc_free(doc);return okay;
}

static int video_layout(yyjson_val *root,yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *error){
    yyjson_val *rows=last(root,"cues"),*bi=last(root,"bilingual");
    uint32_t w,h,primary,secondary;
    if(!yyjson_is_arr(rows)||!yyjson_is_bool(bi)||!u32(last(root,"width"),&w)||!u32(last(root,"height"),&h)||
       !u32(last(root,"primary_percent"),&primary)||!u32(last(root,"secondary_percent"),&secondary))
        return fail(error,503,"synthetic ASS inputs outside qualified bounds");
    size_t n=yyjson_arr_size(rows),i,count,budget=2048U;
    if(n>MAX_CUES)return fail(error,400,"too many subtitle cues");
    cue *cues=calloc(n?n:1U,sizeof(*cues));buffer result={0};int status=500;
    if(!cues)return fail(error,500,"unable to allocate ASS cue projection");
    yyjson_val *row;bool bilingual=yyjson_get_bool(bi);
    yyjson_arr_foreach(rows,i,count,row){
        if(!typed_cue(row,&cues[i])){status=fail(error,503,"synthetic ASS typed cue outside qualified bounds");goto done;}
        if(!icu_version()||!qualify_text(cues[i].text)||(bilingual&&!qualify_text(cues[i].secondary))){
            status=fail(error,503,"ASS text outside qualified Unicode domain");goto done;
        }
        size_t text=cues[i].text.n+(bilingual?cues[i].secondary.n:0U);
        if(budget>OUTPUT_MAX-160U||text>(OUTPUT_MAX-budget-160U)/24U){
            status=fail(error,503,"ASS layout projection exceeds qualified bounds");goto done;
        }
        budget+=160U+text*24U;
    }
    status=compose(cues,n,bilingual,w,h,primary,secondary,false,&result,error);
    if(status==200&&!(*body=yyjson_mut_strncpy(doc,result.s,result.n)))status=fail(error,500,"cannot copy ASS layout");
done:
    free(cues);free(result.s);return status;
}
static int width_probe(yyjson_val *root,yyjson_mut_doc *doc,yyjson_mut_val **body,vr_error *error){
    span text=string(last(root,"text"));
    if(!text.s||!icu_version()||!qualify_text(text))return fail(error,503,"ASS width probe outside qualified domain");
    yyjson_mut_val *arr=yyjson_mut_arr(doc);if(!arr)return fail(error,500,"unable to allocate width probe");
    size_t count=0U;
    for(int32_t i=0;i<(int32_t)text.n;){
        UChar32 cp;U8_NEXT((const uint8_t*)text.s,i,(int32_t)text.n,cp);
        if(++count>WIDTH_PROBE_MAX)return fail(error,503,"ASS width probe exceeds qualified bounds");
        if(!yyjson_mut_arr_add_uint(doc,arr,width100(cp)))return fail(error,500,"unable to allocate width probe");
    }
    *body=arr;return 200;
}
int vr_subtitle_ass_layout(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic ASS input exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"synthetic ASS JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(doc);span op=string(last(root,"op"));size_t nodes=0U;
    int status=503;yyjson_mut_doc *out=NULL;yyjson_mut_val *body=NULL;
    if(!qualify(root,0U,&nodes)){status=fail(error,503,"synthetic ASS Value outside qualified bounds");goto done;}
    out=yyjson_mut_doc_new(NULL);if(!out){status=fail(error,500,"unable to allocate ASS projection");goto done;}
    if(eq(op,"layout"))status=video_layout(root,out,&body,error);
    else if(eq(op,"width"))status=width_probe(root,out,&body,error);
    else status=fail(error,503,"synthetic ASS operation outside qualified bounds");
    if(status!=200)goto done;
    yyjson_mut_doc_set_root(out,body);size_t bytes=0U;
    *response=yyjson_mut_write(out,0U,&bytes);
    if(!*response){status=fail(error,500,"unable to encode ASS projection");goto done;}
    if(bytes>OUTPUT_MAX){free(*response);*response=NULL;status=fail(error,503,"ASS projection exceeds qualified bounds");goto done;}
    vr_error_clear(error);
done:
    yyjson_mut_doc_free(out);yyjson_doc_free(doc);return status;
}
