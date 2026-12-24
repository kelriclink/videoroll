#include "videoroll/dubbing_progress_projection.h"
#include "yyjson.h"
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <string.h>
#include <unicode/utf8.h>
#define INPUT_MAX (1024U*1024U)
#define NODE_MAX 16384U
#define OBJECT_MAX 128U
#define ARRAY_MAX 1024U
#define STRING_MAX 8192U
#define TOTAL_TEXT_MAX 131072U
typedef struct {const char *s;size_t n;} span;
typedef enum {NUMBER_U,NUMBER_I,NUMBER_F} number_kind;
typedef struct {number_kind kind;uint64_t u;int64_t i;double f;} number;
typedef struct {const char *phase;uint64_t progress;} native_result;
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==400?VR_ERROR_INVALID_ARGUMENT:status==503?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);
    return status;
}
static span lit(const char *s){return (span){s,strlen(s)};}
static span string(yyjson_val *v){return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};}
static bool same_span(span a,span b){return a.s&&b.s&&a.n==b.n&&!memcmp(a.s,b.s,a.n);}
static bool eq(span s,const char *b){return same_span(s,lit(b));}
static yyjson_val *last_key(yyjson_val *obj,span name){
    yyjson_val *key,*v,*out=NULL;size_t i,n;
    if(yyjson_is_obj(obj)){yyjson_obj_foreach(obj,i,n,key,v){if(same_span(string(key),name))out=v;}}
    return out;
}
static yyjson_val *last(yyjson_val *obj,const char *name){return last_key(obj,lit(name));}
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static bool read_number(yyjson_val *v,number *out){
    const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0U,digits=0U,fraction=0U;
    if(!s||!n)return false;
    bool negative=s[0]=='-',decimal=false;uint64_t magnitude=0U,denominator=1U;
    if(negative)++i;
    for(;i<n;++i){
        unsigned char c=(unsigned char)s[i];
        if(c=='.'&&!decimal&&digits){decimal=true;continue;}
        if(!digit(c))return false;
        unsigned int d=(unsigned int)(c-'0');
        if(magnitude>(UINT64_MAX-d)/10U||++digits>20U)return false;
        magnitude=magnitude*10U+d;
        if(decimal){if(++fraction>15U)return false;denominator*=10U;}
    }
    if(!digits)return false;
    number x={0};
    if(decimal){
        if(digits>15U||!fraction)return false;
        x.kind=NUMBER_F;double f=(double)magnitude/(double)denominator;x.f=negative?-f:f;
    }else if(negative){
        /* Raw -0 has a distinct serde float representation; hold this
         * spelling instead of silently assigning an integer type. */
        if(!magnitude||magnitude>UINT64_C(9223372036854775808))return false;
        x.kind=NUMBER_I;x.i=magnitude==UINT64_C(9223372036854775808)?INT64_MIN:-(int64_t)magnitude;
    }else{x.kind=NUMBER_U;x.u=magnitude;}
    if(out)*out=x;
    return true;
}
static bool budget_text(span s,size_t *bytes){
    if(s.n>STRING_MAX||s.n>TOTAL_TEXT_MAX-*bytes)return false;
    *bytes+=s.n;return true;
}
static bool qualify(yyjson_val *v,unsigned int depth,size_t *nodes,size_t *bytes){
    if(++*nodes>NODE_MAX)return false;
    if(yyjson_is_raw(v))return read_number(v,NULL);
    if(yyjson_is_str(v))return budget_text(string(v),bytes);
    if(!yyjson_is_obj(v)&&!yyjson_is_arr(v))return true;
    if(depth>=32U)return false;
    yyjson_val *key,*item;size_t i,n;
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>OBJECT_MAX)return false;
        yyjson_obj_foreach(v,i,n,key,item){
            if(!budget_text(string(key),bytes)||!qualify(item,depth+1U,nodes,bytes))return false;
        }
    }else{
        if(yyjson_arr_size(v)>ARRAY_MAX)return false;
        yyjson_arr_foreach(v,i,n,item){if(!qualify(item,depth+1U,nodes,bytes))return false;}
    }
    return true;
}
static bool as_f64(yyjson_val *v,double *out){
    number x;if(!read_number(v,&x))return false;
    *out=x.kind==NUMBER_F?x.f:x.kind==NUMBER_I?(double)x.i:(double)x.u;return true;
}
static bool as_i64(yyjson_val *v,int64_t *out){
    number x;if(!read_number(v,&x)||x.kind==NUMBER_F)return false;
    if(x.kind==NUMBER_U){if(x.u>(uint64_t)INT64_MAX)return false;*out=(int64_t)x.u;}
    else *out=x.i;
    return true;
}
static bool number_equal(yyjson_val *a,yyjson_val *b){
    number x,y;
    if(!read_number(a,&x)||!read_number(b,&y)||x.kind!=y.kind)return false;
    if(x.kind==NUMBER_U)return x.u==y.u;
    if(x.kind==NUMBER_I)return x.i==y.i;
    return x.f==y.f;
}
static bool nullish(yyjson_val *v){return !v||yyjson_is_null(v);}
/* Serde Value equality for the qualified raw JSON subset. Last object key
 * wins (including NUL-bearing keys), order is immaterial, numeric kinds
 * remain distinct. Missing path values are null, but object key presence
 * remains significant. */
static bool value_equal(yyjson_val *a,yyjson_val *b){
    if(nullish(a)||nullish(b))return nullish(a)&&nullish(b);
    if(yyjson_is_raw(a)||yyjson_is_raw(b))return number_equal(a,b);
    if(yyjson_is_str(a)||yyjson_is_str(b))return same_span(string(a),string(b));
    if(yyjson_is_bool(a)||yyjson_is_bool(b))return yyjson_is_bool(a)&&yyjson_is_bool(b)&&yyjson_get_bool(a)==yyjson_get_bool(b);
    if(yyjson_is_arr(a)&&yyjson_is_arr(b)){
        size_t n=yyjson_arr_size(a);if(n!=yyjson_arr_size(b))return false;
        yyjson_val *v;size_t i,count;
        yyjson_arr_foreach(a,i,count,v){if(!value_equal(v,yyjson_arr_get(b,i)))return false;}
        return true;
    }
    if(yyjson_is_obj(a)&&yyjson_is_obj(b)){
        yyjson_val *key,*v;size_t i,n,c1=0U,c2=0U;
        yyjson_obj_foreach(a,i,n,key,v){
            span k=string(key);if(last_key(a,k)!=v)continue;
            yyjson_val *other=last_key(b,k);
            if(!other||!value_equal(v,other))return false;
            ++c1;
        }
        yyjson_obj_foreach(b,i,n,key,v){if(last_key(b,string(key))==v)++c2;}
        return c1==c2;
    }
    return false;
}
static yyjson_mut_val *copy_value(yyjson_mut_doc *d,yyjson_val *v){
    if(nullish(v))return yyjson_mut_null(d);
    if(yyjson_is_str(v)){span s=string(v);return yyjson_mut_strncpy(d,s.s,s.n);}
    if(yyjson_is_bool(v))return yyjson_mut_bool(d,yyjson_get_bool(v));
    if(yyjson_is_raw(v)){
        number n;if(!read_number(v,&n))return NULL;
        if(n.kind==NUMBER_U)return yyjson_mut_uint(d,n.u);
        if(n.kind==NUMBER_I)return yyjson_mut_int(d,n.i);
        return yyjson_mut_real(d,n.f);
    }
    if(yyjson_is_arr(v)){
        yyjson_mut_val *a=yyjson_mut_arr(d);if(!a)return NULL;
        yyjson_val *item;size_t i,n;
        yyjson_arr_foreach(v,i,n,item){
            yyjson_mut_val *copy=copy_value(d,item);if(!copy||!yyjson_mut_arr_append(a,copy))return NULL;
        }
        return a;
    }
    if(yyjson_is_obj(v)){
        yyjson_mut_val *o=yyjson_mut_obj(d);if(!o)return NULL;
        yyjson_val *key,*item;size_t i,n;
        yyjson_obj_foreach(v,i,n,key,item){
            span k=string(key);if(last_key(v,k)!=item)continue;
            yyjson_mut_val *kcopy=yyjson_mut_strncpy(d,k.s,k.n),*copy=copy_value(d,item);
            if(!kcopy||!copy||!yyjson_mut_obj_add(o,kcopy,copy))return NULL;
        }
        return o;
    }
    return NULL;
}
static double clamp(double x,double lo,double hi){return x<lo?lo:x>hi?hi:x;}
static bool terminal(yyjson_val *row){
    span status=string(last(row,"status"));return eq(status,"succeeded")||eq(status,"skipped");
}
static native_result progress(yyjson_val *value){
    span stage=string(last(value,"current_stage"));if(!stage.s)stage=lit("");
    yyjson_val *rows=last(value,"stages"),*v;size_t count=yyjson_arr_size(rows),completed=0U,i,n;
    count=count<1U?1U:count>64U?64U:count;
    double partial=0.0;bool selected=false;
    if(yyjson_is_arr(rows)){
        yyjson_arr_foreach(rows,i,n,v){
            bool done=terminal(v);
            if(done)++completed;
            if(!selected&&!done&&same_span(string(last(v,"name")),stage)){
                double x;
                if(as_f64(last(v,"progress"),&x)&&isfinite(x))partial=clamp(x,0.0,100.0);
                selected=true; /* First match, even if progress missing. */
            }
        }
    }
    if(completed>count)completed=count;
    uint64_t percentage=(uint64_t)clamp(floor(((double)completed+partial/100.0)*96.0/(double)count),1.0,96.0);
    const char *phase="preparing";
    if(eq(stage,"tts"))phase="synthesizing";
    else if(eq(stage,"waiting_demucs")||eq(stage,"waiting_voxcpm"))phase="waiting_gpu";
    else if(eq(stage,"waiting_merge_audio"))phase="waiting_cpu";
    else if(eq(stage,"merge_audio")||eq(stage,"split_audio"))phase="aligning";
    else if(eq(stage,"merge_video"))phase="mixing";
    else if(eq(stage,"render_video"))phase="rendering";
    return (native_result){phase,percentage};
}
static yyjson_mut_val *native_pair(yyjson_mut_doc *d,native_result result){
    yyjson_mut_val *a=yyjson_mut_arr(d);
    if(!a||!yyjson_mut_arr_add_strcpy(d,a,result.phase)||!yyjson_mut_arr_add_uint(d,a,result.progress))return NULL;
    return a;
}
static bool append_copy(yyjson_mut_doc *d,yyjson_mut_val *a,yyjson_val *v){
    yyjson_mut_val *copy=copy_value(d,v);return copy&&yyjson_mut_arr_append(a,copy);
}
static yyjson_mut_val *sample(yyjson_mut_doc *d,yyjson_val *value,native_result result){
    yyjson_val *stage=last(value,"current_stage"),*rows=last(value,"stages"),*row=NULL,*v;size_t i,n;
    if(yyjson_is_arr(rows)){
        yyjson_arr_foreach(rows,i,n,v){
            if(value_equal(last(v,"name"),stage)){row=v;break;}
        }
    }
    yyjson_mut_val *a=yyjson_mut_arr(d),*pair=native_pair(d,result);
    if(!a||!pair||!yyjson_mut_arr_append(a,pair)||!append_copy(d,a,stage)||
       !append_copy(d,a,last(value,"engine"))||!append_copy(d,a,last(value,"segments_completed"))||
       !append_copy(d,a,last(value,"segments_total"))||!append_copy(d,a,last(value,"cpu_ready"))||
       !append_copy(d,a,last(row,"progress"))||!append_copy(d,a,last(row,"message")))return NULL;
    return a;
}
static span take_scalars(span s,size_t limit){
    int32_t i=0;size_t count=0U;
    while(i<(int32_t)s.n&&count<limit){
        UChar32 c;U8_NEXT((const uint8_t*)s.s,i,(int32_t)s.n,c);(void)c;++count;
    }
    return (span){s.s,(size_t)i};
}
static bool add_string(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,span s){
    yyjson_mut_val *v=s.s?yyjson_mut_strncpy(d,s.s,s.n):yyjson_mut_null(d);
    return v&&yyjson_mut_obj_add_val(d,o,key,v);
}
static int64_t wrap_i32(int64_t n){
    uint32_t low=(uint32_t)(uint64_t)n;
    return low>(uint32_t)INT32_MAX?(int64_t)low-INT64_C(4294967296):(int64_t)low;
}
static bool add_optional_int(yyjson_mut_doc *d,yyjson_mut_val *o,const char *key,yyjson_val *v,bool bounded){
    int64_t n;yyjson_mut_val *item;
    if(as_i64(v,&n)){
        n=bounded?(n<0?0:n>100?100:n):wrap_i32(n);
        item=yyjson_mut_int(d,n);
    }else item=yyjson_mut_null(d);
    return item&&yyjson_mut_obj_add_val(d,o,key,item);
}
/* Pure bind-field display projection from save_progress; no SQL/current
 * result, monotonic update, lease, write, or actual worker is represented. */
static yyjson_mut_val *bind_projection(yyjson_mut_doc *d,yyjson_val *value,native_result result,int64_t attempt){
    span stage=string(last(value,"current_stage")),engine=string(last(value,"engine"));
    if(!stage.s)stage=lit("");
    if(!engine.s)engine=lit("youdub");
    stage=take_scalars(stage,64U);
    yyjson_val *rows=last(value,"stages"),*row=NULL,*v;size_t i,n;
    if(yyjson_is_arr(rows)){
        yyjson_arr_foreach(rows,i,n,v){
            if(same_span(string(last(v,"name")),stage)){row=v;break;}
        }
    }
    span message=string(last(row,"message"));
    if(message.s)message=take_scalars(message,300U);
    yyjson_val *cpu=last(value,"cpu_ready");
    yyjson_mut_val *o=yyjson_mut_obj(d);
    if(!o||!yyjson_mut_obj_add_strcpy(d,o,"phase",result.phase)||
       !yyjson_mut_obj_add_uint(d,o,"progress",result.progress)||
       !add_string(d,o,"stage",stage)||!add_string(d,o,"engine",engine)||
       !yyjson_mut_obj_add_int(d,o,"attempt",attempt)||
       !add_optional_int(d,o,"segments_completed",last(value,"segments_completed"),false)||
       !add_optional_int(d,o,"segments_total",last(value,"segments_total"),false)||
       !add_optional_int(d,o,"stage_progress",last(row,"progress"),true)||
       !add_string(d,o,"message",message)||!yyjson_mut_obj_add_bool(d,o,"cpu_ready",yyjson_is_bool(cpu)&&yyjson_get_bool(cpu)))
        return NULL;
    return o;
}
int vr_dubbing_progress_projection(const char *raw,size_t length,char **response,vr_error *error){
    *response=NULL;
    if(length>INPUT_MAX)return fail(error,503,"synthetic progress input outside qualified bounds");
    yyjson_doc *input=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
    if(!input)return fail(error,400,"synthetic progress JSON invalid");
    yyjson_val *root=yyjson_doc_get_root(input);size_t nodes=0U,bytes=0U;
    int status=503;yyjson_mut_doc *d=NULL;
    if(!qualify(root,0U,&nodes,&bytes)){status=fail(error,503,"synthetic progress Value outside qualified bounds");goto done;}
    int64_t attempt;
    if(!as_i64(last(root,"attempt"),&attempt)||attempt<INT32_MIN||attempt>INT32_MAX){
        status=fail(error,503,"synthetic progress attempt outside qualified i32");goto done;
    }
    d=yyjson_mut_doc_new(NULL);
    if(!d){status=fail(error,500,"unable to allocate synthetic progress projection");goto done;}
    yyjson_val *value=last(root,"value");
    native_result result=progress(value);
    yyjson_mut_val *body=yyjson_mut_obj(d),*pair=native_pair(d,result),*observed=sample(d,value,result),*bindings=bind_projection(d,value,result,attempt);
    if(!body||!pair||!observed||!bindings||!yyjson_mut_obj_add_val(d,body,"native",pair)||
       !yyjson_mut_obj_add_val(d,body,"sample",observed)||!yyjson_mut_obj_add_val(d,body,"bind",bindings)){
        status=fail(error,500,"unable to allocate synthetic progress projection");goto done;
    }
    yyjson_mut_doc_set_root(d,body);
    *response=yyjson_mut_write(d,0U,NULL);
    if(!*response){status=fail(error,500,"unable to encode synthetic progress projection");goto done;}
    vr_error_clear(error);status=200;
done:
    yyjson_mut_doc_free(d);yyjson_doc_free(input);return status;
}
