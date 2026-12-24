#include "videoroll/subtitle_selective_merge.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define SNAPSHOT_MAX (8U*1024U*1024U)
#define OUTPUT_MAX (16U*1024U*1024U)
#define MAX_CUES 5000U
#define INPUT_CUE_CAP 10000U
#define VALUE_NODES 262144U
#define MAX_EDIT_COUNT 5000U
typedef struct {const char *s; size_t n;} span;
typedef struct {
    uint64_t start,end;
    span text,secondary;
    bool confidence_present;
    double confidence;
} cue;
typedef struct {uint64_t magnitude,denominator;bool negative,decimal;} number;

static int fail(vr_error *error,int status,const char *detail) {
    vr_error_set(error,status==400?VR_ERROR_INVALID_ARGUMENT:status==409?VR_ERROR_CONFLICT:
        status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",detail);
    return status;
}
/* serde_json first parses the whole Value. Preserve all qualified u64/i64
 * integer variants and short decimal spellings (exact significand and
 * denominator before f64 division); hold other numerics rather than alter
 * a typed cue's confidence, or skip invalid hidden metadata on accident. */
static bool read_number(const yyjson_val *v,number *out) {
    const char *s=yyjson_get_raw(v);
    size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    number x={.denominator=1U};
    if (s==NULL||n==0U)return false;
    if(s[i]=='-'){x.negative=true;++i;}
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!x.decimal&&digits){x.decimal=true;continue;}
        if(c<'0'||c>'9')return false;
        unsigned int digit=(unsigned int)(c-'0');
        if(x.magnitude>(UINT64_MAX-digit)/10U||++digits>20U)return false;
        x.magnitude=x.magnitude*10U+digit;
        if(x.decimal){if(++fraction>15U)return false;x.denominator*=10U;}
    }
    if(!digits||(x.decimal&&(digits>15U||!fraction))||
       (!x.decimal&&x.negative&&x.magnitude>UINT64_C(9223372036854775808)))return false;
    if(out)*out=x;
    return true;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *nodes){
    if(++*nodes>VALUE_NODES)return false;
    if(yyjson_is_raw(v))return read_number(v,NULL);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=127U)return false;
    yyjson_val *k,*item;size_t i,n;
    if(yyjson_is_obj(v)){yyjson_obj_foreach(v,i,n,k,item){if(!qualify(item,depth+1U,nodes))return false;}}
    else{yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,nodes))return false;}}
    return true;
}
static yyjson_val *last(yyjson_val *obj,const char *name){
    yyjson_val *key,*v,*r=NULL;size_t i,n,len=strlen(name);
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v)
        if(yyjson_get_len(key)==len&&!memcmp(yyjson_get_str(key),name,len))r=v;}
    return r;
}
static span string(yyjson_val *v){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};
}
static bool u64(yyjson_val *v,uint64_t *out){
    number x;
    if(!read_number(v,&x)||x.negative||x.decimal)return false;
    *out=x.magnitude;return true;
}
static bool real(yyjson_val *v,double *out){
    number x;
    if(!read_number(v,&x))return false;
    double d=(double)x.magnitude/(double)x.denominator;
    *out=x.negative?-d:d;return true;
}
/* Rust str::trim on exact Unicode White_Space; preserve inner bytes,
 * NUL and nonspace formats. Return raw scalar count for replacement cap. */
static bool trim(span value,span *result,size_t *chars){
    size_t left=0U,right=0U,count=0U;bool found=false;
    if(value.s==NULL||value.n>(size_t)INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)value.n;){
        int32_t start=i;UChar32 cp;
        U8_NEXT((const uint8_t*)value.s,i,(int32_t)value.n,cp);
        if(cp<0)return false;
        ++count;
        if(!u_isUWhiteSpace(cp)){if(!found){left=(size_t)start;found=true;}right=(size_t)i;}
    }
    *result=(span){value.s+left,right-left};
    if(chars)*chars=count;
    return true;
}
static int parse_array(yyjson_val *v,cue **values,size_t *count,const char *detail,vr_error *e){
    *values=NULL;*count=0U;
    if(!yyjson_is_arr(v))return fail(e,400,detail);
    size_t n=yyjson_arr_size(v);
    if(n>INPUT_CUE_CAP)return fail(e,503,"subtitle cue input exceeds qualified bounds");
    cue *out=calloc(n?n:1U,sizeof(*out));
    if(!out)return fail(e,500,"unable to allocate subtitle cues");
    int status=200;yyjson_val *row;size_t i,len;
    yyjson_arr_foreach(v,i,len,row){
        /* serde derived structs can accept positional arrays. This core
         * explicitly holds that unqualified representation, never claims
         * an object-only parser is the full original decoder. */
        if(yyjson_is_arr(row)){status=fail(e,503,"positional cue shape unqualified");break;}
        cue *c=&out[i];
        c->text=string(last(row,"text"));
        yyjson_val *secondary=last(row,"secondary_text"),*confidence=last(row,"confidence");
        if(!yyjson_is_obj(row)||!u64(last(row,"start_ms"),&c->start)||
           !u64(last(row,"end_ms"),&c->end)||!c->text.s){
            status=fail(e,400,detail);break;
        }
        if(secondary&&!yyjson_is_null(secondary)){
            c->secondary=string(secondary);
            if(!c->secondary.s){status=fail(e,400,detail);break;}
        }
        if(confidence&&!yyjson_is_null(confidence)){
            if(!real(confidence,&c->confidence)){status=fail(e,400,detail);break;}
            c->confidence_present=true;
        }
    }
    if(status!=200){free(out);return status;}
    *values=out;*count=n;return 200;
}
/* subtitles::validate byte lengths; no sorting/overlap rule. */
static int validate(const cue *values,size_t n,vr_error *e){
    if(n>250000U)return fail(e,400,"too many subtitle cues");
    for(size_t i=0U;i<n;++i){
        if(values[i].start>=values[i].end){
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"invalid timing for cue %zu",i);return 400;
        }
        if(values[i].text.n>20000U){
            vr_error_set(e,VR_ERROR_INVALID_ARGUMENT,"cue %zu too long",i);return 400;
        }
    }
    return 200;
}
static yyjson_mut_val *projection(yyjson_mut_doc *doc,const cue *c){
    yyjson_mut_val *obj=yyjson_mut_obj(doc);
    if(!obj||!yyjson_mut_obj_add_uint(doc,obj,"start_ms",c->start)||
       !yyjson_mut_obj_add_uint(doc,obj,"end_ms",c->end)||
       !yyjson_mut_obj_add_strncpy(doc,obj,"text",c->text.s,c->text.n))return NULL;
    if(c->secondary.s){
        if(!yyjson_mut_obj_add_strncpy(doc,obj,"secondary_text",c->secondary.s,c->secondary.n))return NULL;
    }else if(!yyjson_mut_obj_add_null(doc,obj,"secondary_text"))return NULL;
    if(c->confidence_present&&!yyjson_mut_obj_add_real(doc,obj,"confidence",c->confidence))return NULL;
    return obj;
}
int vr_subtitle_selective_merge(const char *snapshot,size_t snapshot_length,
                                const uint64_t *indices,size_t index_count,
                                const vr_selective_replacement *replacements,size_t replacement_count,
                                char **response,vr_error *error){
    if(response)*response=NULL;
    if(!response||!snapshot||(index_count&&!indices)||(replacement_count&&!replacements))
        return fail(error,400,"invalid selective merge input");
    if(snapshot_length>SNAPSHOT_MAX)return fail(error,400,"subtitle snapshot exceeds 8 MiB");
    yyjson_doc *doc=yyjson_read(snapshot,snapshot_length,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return fail(error,400,"subtitle snapshot has invalid JSON");
    yyjson_val *metadata=yyjson_doc_get_root(doc);
    size_t nodes=0U,ns=0U,nt=0U;
    cue *source=NULL,*edited=NULL;
    yyjson_mut_doc *output=NULL;
    int status=503;
    if(!qualify(metadata,0U,&nodes)){status=fail(error,503,"snapshot JSON exceeds qualified bounds");goto done;}
    yyjson_val *translation=last(metadata,"translation");
    if(!yyjson_is_bool(translation)||!yyjson_get_bool(translation)){
        status=fail(error,409,"full translated subtitle snapshot required");goto done;
    }
    status=parse_array(last(metadata,"source"),&source,&ns,"subtitle source snapshot missing or invalid",error);
    if(status!=200)goto done;
    status=parse_array(last(metadata,"translated"),&edited,&nt,"subtitle aligned translations missing or invalid",error);
    if(status!=200)goto done;
    if(!ns||ns>MAX_CUES||ns!=nt){
        status=fail(error,409,"subtitle source and translated segments are not aligned");goto done;
    }
    status=validate(source,ns,error);if(status!=200)goto done;
    status=validate(edited,nt,error);if(status!=200)goto done;
    for(size_t i=0U;i<ns;++i){
        span a,b;
        if(source[i].start!=edited[i].start||source[i].end!=edited[i].end||
           !trim(source[i].text,&a,NULL)||!trim(edited[i].text,&b,NULL)||!a.n||!b.n){
            status=fail(error,409,"subtitle timing or content no longer aligns");goto done;
        }
    }
    if(index_count!=replacement_count||!index_count){
        status=fail(error,400,"replacement count mismatch");goto done;
    }
    if(index_count>MAX_EDIT_COUNT){status=fail(error,503,"edit count exceeds qualified bounds");goto done;}
    /* Pure merge permits sequential duplicate and out-of-order indices.
     * The original worker validates a sorted/distinct persisted plan
     * before invoking this helper. In particular validate BYTE length
     * only after all edits, not while an earlier value may be replaced. */
    for(size_t i=0U;i<index_count;++i){
        span replacement={replacements[i].text,replacements[i].length},clean;
        size_t chars;
        if(!indices[i]||indices[i]>(uint64_t)nt||replacement.n>24000U||
           !trim(replacement,&clean,&chars)||!clean.n||chars>6000U){
            status=fail(error,400,"invalid replacement translation");goto done;
        }
        edited[(size_t)indices[i]-1U].text=clean;
    }
    status=validate(edited,nt,error);if(status!=200)goto done;
    /* Before allocating the output, bound a conservative wire estimate:
     * fixed cue fields plus worst-case escaped bytes for both strings.
     * The original pure helper can be larger; hold rather than materialize
     * an unbounded projection, and still check the final actual length. */
    size_t budget=2U;
    for(size_t i=0U;i<nt;++i){
        if(budget>OUTPUT_MAX-160U)goto too_large;
        budget+=160U;
        if(edited[i].text.n>(OUTPUT_MAX-budget)/6U)goto too_large;
        budget+=edited[i].text.n*6U;
        if(edited[i].secondary.n>(OUTPUT_MAX-budget)/6U)goto too_large;
        budget+=edited[i].secondary.n*6U;
    }
    output=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr=output?yyjson_mut_arr(output):NULL;
    if(!arr){status=fail(error,500,"unable to allocate merged cue projection");goto done;}
    yyjson_mut_doc_set_root(output,arr);
    for(size_t i=0U;i<nt;++i){
        yyjson_mut_val *obj=projection(output,&edited[i]);
        if(!obj||!yyjson_mut_arr_add_val(arr,obj)){
            status=fail(error,500,"unable to allocate merged cue projection");goto done;
        }
    }
    size_t bytes=0U;
    *response=yyjson_mut_write(output,0U,&bytes);
    if(!*response){status=fail(error,500,"unable to encode merged cue projection");goto done;}
    if(bytes>OUTPUT_MAX){free(*response);*response=NULL;status=fail(error,503,"merged cue projection exceeds bounds");goto done;}
    vr_error_clear(error);status=200;
    goto done;
too_large:
    status=fail(error,503,"merged cue projection exceeds bounds");
done:
    yyjson_mut_doc_free(output);
    free(source);free(edited);
    yyjson_doc_free(doc);
    return status;
}
