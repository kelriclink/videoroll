#include "videoroll/subtitle_legacy_cues.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define INPUT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (32U*1024U*1024U)
#define MAX_CUES 100000U
#define MAX_NODES 1000000U
typedef struct {const char *s;size_t n;} span;
typedef struct {
    uint64_t start,end;
    span text,secondary;
    bool confidence_present;
    double confidence;
} cue;

static int fail(vr_error *error,int status,const char *detail){
    vr_error_set(error,status==400?VR_ERROR_INVALID_ARGUMENT:status==409?VR_ERROR_CONFLICT:
        status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
/* Qualified whole serde Value numbers: full i64/u64 integer variants and
 * short decimal spellings with exact integer significand/denominator
 * before f64 division. Hold exponents/larger decimal or other ambiguous
 * numeric values, including ignored fields, instead of altering decode. */
static bool number(yyjson_val *v,double *out){
    const char *s=yyjson_get_raw(v);
    size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    uint64_t magnitude=0U,denominator=1U;
    bool negative=false,decimal=false;
    if(!s||!n)return false;
    if(s[i]=='-'){negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!decimal&&digits){decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int digit=(unsigned int)(c-'0');
        if(magnitude>(UINT64_MAX-digit)/10U||++digits>20U)return false;
        magnitude=magnitude*10U+digit;
        if(decimal){if(++fraction>15U)return false;denominator*=10U;}
    }
    if(!digits||(decimal&&(digits>15U||!fraction))||
       (!decimal&&negative&&magnitude>UINT64_C(9223372036854775808)))return false;
    double x=(double)magnitude/(double)denominator;
    if(out)*out=negative?-x:x;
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
static yyjson_val *last(yyjson_val *row,const char *name){
    yyjson_val *key,*item,*result=NULL;size_t i,n,len=strlen(name);
    if(yyjson_is_obj(row)){yyjson_obj_foreach(row,i,n,key,item)
        if(yyjson_get_len(key)==len&&!memcmp(yyjson_get_str(key),name,len))result=item;}
    return result;
}
static span string(yyjson_val *v){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};
}
static bool nonblank(span s){
    if(!s.s||s.n>(size_t)INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;
        U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,cp);
        if(cp<0)return false;
        if(!u_isUWhiteSpace(cp))return true;
    }
    return false;
}
/* Rust f64::round (half away from zero) on seconds * 1000.
 * Do NOT emulate with trunc(x+0.5), which can cross a half boundary
 * through a second floating rounding. Range checked before the cast. */
static bool stamp(yyjson_val *row,const char *name,uint64_t *out){
    double value;
    if(!number(last(row,name),&value)||!isfinite(value)||value<0.0||value>48.0*3600.0)return false;
    *out=(uint64_t)round(value*1000.0);
    return true;
}
static yyjson_mut_val *projection(yyjson_mut_doc *doc,const cue *c){
    yyjson_mut_val *row=yyjson_mut_obj(doc);
    if(!row||!yyjson_mut_obj_add_uint(doc,row,"start_ms",c->start)||
       !yyjson_mut_obj_add_uint(doc,row,"end_ms",c->end)||
       !yyjson_mut_obj_add_strncpy(doc,row,"text",c->text.s,c->text.n))return NULL;
    if(c->secondary.s){
        if(!yyjson_mut_obj_add_strncpy(doc,row,"secondary_text",c->secondary.s,c->secondary.n))return NULL;
    }else if(!yyjson_mut_obj_add_null(doc,row,"secondary_text"))return NULL;
    if(c->confidence_present&&!yyjson_mut_obj_add_real(doc,row,"confidence",c->confidence))return NULL;
    return row;
}
int vr_subtitle_legacy_cues(const char *bytes,size_t length,char **response,vr_error *error){
    if(response)*response=NULL;
    if(!response||!bytes)return fail(error,400,"invalid legacy cue input");
    if(length>INPUT_MAX)return fail(error,503,"legacy cue input exceeds qualified bounds");
    yyjson_doc *doc=yyjson_read(bytes,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,409,"invalid legacy subtitle JSON");
    yyjson_val *rows=yyjson_doc_get_root(doc);
    size_t nodes=0U;
    cue *cues=NULL;
    yyjson_mut_doc *output=NULL;
    int status=409;
    if(!yyjson_is_arr(rows)){status=fail(error,409,"invalid legacy subtitle JSON");goto done;}
    if(!qualify(rows,0U,&nodes)){status=fail(error,503,"legacy cue JSON exceeds qualified bounds");goto done;}
    size_t count=yyjson_arr_size(rows);
    if(!count||count>MAX_CUES){status=fail(error,409,"legacy snapshot cue count invalid");goto done;}
    cues=calloc(count,sizeof(*cues));
    if(!cues){status=fail(error,500,"unable to allocate legacy cues");goto done;}
    size_t i,n;yyjson_val *row;
    /* Match Rust conversion order. Text and secondary validation precede
     * start then end per row. Preserve raw nonblank strings, not trim them.
     * Collect every typed row BEFORE validate() and timeline order. */
    yyjson_arr_foreach(rows,i,n,row){
        cue *c=&cues[i];
        c->text=string(last(row,"text"));
        if(!nonblank(c->text)){status=fail(error,409,"empty legacy subtitle cue");goto done;}
        span secondary=string(last(row,"secondary_text"));
        if(nonblank(secondary)){
            if(secondary.n>20000U){status=fail(error,409,"legacy secondary cue too long");goto done;}
            c->secondary=secondary;
        }
        if(!stamp(row,"start",&c->start)||!stamp(row,"end",&c->end)){
            status=fail(error,409,"invalid legacy cue time");goto done;
        }
        double confidence;
        if(number(last(row,"confidence"),&confidence)&&isfinite(confidence)&&confidence>=0.0&&confidence<=1.0){
            c->confidence_present=true;c->confidence=confidence;
        }
    }
    /* Original subtitles::validate first, then monotonic start. Equal
     * starts and overlap are allowed; no sorting, no repair. */
    for(i=0U;i<count;++i){
        if(cues[i].start>=cues[i].end){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid timing for cue %zu",i);
            status=400;goto done;
        }
        if(cues[i].text.n>20000U){
            vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"cue %zu too long",i);
            status=400;goto done;
        }
    }
    for(i=1U;i<count;++i){
        if(cues[i-1U].start>cues[i].start){
            status=fail(error,409,"legacy subtitle timeline is not ordered");goto done;
        }
    }
    /* Conservative preallocation bound, fixed fields plus worst-case
     * escaped bytes of each string. Original unbounded pure projection is
     * held rather than truncated if it exceeds this supported budget. */
    size_t budget=2U;
    for(i=0U;i<count;++i){
        if(budget>OUTPUT_MAX-160U)goto too_large;
        budget+=160U;
        if(cues[i].text.n>(OUTPUT_MAX-budget)/6U)goto too_large;
        budget+=cues[i].text.n*6U;
        if(cues[i].secondary.n>(OUTPUT_MAX-budget)/6U)goto too_large;
        budget+=cues[i].secondary.n*6U;
    }
    output=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr=output?yyjson_mut_arr(output):NULL;
    if(!arr){status=fail(error,500,"unable to allocate native cue projection");goto done;}
    yyjson_mut_doc_set_root(output,arr);
    for(i=0U;i<count;++i){
        yyjson_mut_val *v=projection(output,&cues[i]);
        if(!v||!yyjson_mut_arr_add_val(arr,v)){
            status=fail(error,500,"unable to allocate native cue projection");goto done;
        }
    }
    size_t output_length=0U;
    *response=yyjson_mut_write(output,0U,&output_length);
    if(!*response){status=fail(error,500,"unable to encode native cue projection");goto done;}
    if(output_length>OUTPUT_MAX){free(*response);*response=NULL;goto too_large;}
    vr_error_clear(error);status=200;goto done;
too_large:
    status=fail(error,503,"native cue projection exceeds qualified bounds");
done:
    yyjson_mut_doc_free(output);
    free(cues);yyjson_doc_free(doc);
    return status;
}
