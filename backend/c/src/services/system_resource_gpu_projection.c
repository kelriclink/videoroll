#define _GNU_SOURCE
#include "videoroll/system_resource_gpu_projection.h"
#include "videoroll/system_resource_probe.h"
#include "yyjson.h"
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define CSV_CAP (128U*1024U)
#define PMU_CAP (512U*1024U)
#define OUT_CAP (4U*1024U*1024U)
typedef struct {const unsigned char *p;size_t n;} span;
typedef struct {yyjson_mut_doc *doc;bool ok;} build;
typedef struct {const char *key;size_t len,index;yyjson_val *value;} entry;
static bool utf8(const unsigned char *s,size_t n){
    if(!s||n>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT(s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
static bool line(span *s,span *out){
    if(!s->n)return false;
    const unsigned char *p=memchr(s->p,'\n',s->n);
    size_t n=p?(size_t)(p-s->p):s->n;
    *out=(span){s->p,n};
    if(p&&n&&out->p[n-1U]=='\r')--out->n;
    size_t used=n+(p?1U:0U);s->p+=used;s->n-=used;return true;
}
static span trim(span s){
    int32_t a=0,b=(int32_t)s.n;
    while(a<b){int32_t i=a;UChar32 cp;U8_NEXT(s.p,i,b,cp);if(cp<0||!u_isUWhiteSpace(cp))break;a=i;}
    while(a<b){int32_t i=b;UChar32 cp;U8_PREV(s.p,a,i,cp);if(cp<0||!u_isUWhiteSpace(cp))break;b=i;}
    return (span){s.p+a,(size_t)(b-a)};
}
static bool csv8(span s,span out[8]){
    for(size_t i=0;i<8U;++i){
        const unsigned char *p=memchr(s.p,',',s.n);
        if((i<7U&&!p)||(i==7U&&p))return false;
        size_t n=p?(size_t)(p-s.p):s.n;
        out[i]=trim((span){s.p,n});
        if(p){s.p+=n+1U;s.n-=n+1U;}
    }
    return true;
}
static bool integer(span s,uint64_t limit,uint64_t *out){
    size_t i=s.n&&s.p[0]=='+'?1U:0U;if(i==s.n)return false;
    uint64_t n=0;
    for(;i<s.n;++i){unsigned char c=s.p[i];if(c<'0'||c>'9')return false;
        uint64_t d=(uint64_t)(c-'0');if(n>(limit-d)/10U)return false;n=n*10U+d;}
    *out=n;return true;
}
static bool digit(char c){return c>='0'&&c<='9';}
static bool decimal(const char *s){
    if(*s=='+'||*s=='-')++s;
    bool found=false;
    while(digit(*s)){found=true;++s;}
    if(*s=='.'){++s;while(digit(*s)){found=true;++s;}}
    if(!found)return false;
    if(*s=='e'||*s=='E'){++s;if(*s=='+'||*s=='-')++s;if(!digit(*s))return false;while(digit(*s))++s;}
    return !*s;
}
static bool number(span s,locale_t locale,double *out){
    /* Bounded NVIDIA CLI numeric token; nonfinite/nonnumeric/negative null. */
    if(!s.n||s.n>=128U||memchr(s.p,0,s.n))return false;
    char text[128],*end=NULL;memcpy(text,s.p,s.n);text[s.n]=0;
    if(!decimal(text))return false;
    double v=strtod_l(text,&end,locale);
    if(!end||*end||!isfinite(v)||v<0.)return false;
    *out=v;return true;
}
static yyjson_mut_val *object(build *b){yyjson_mut_val *v=yyjson_mut_obj(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *array(build *b){yyjson_mut_val *v=yyjson_mut_arr(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *nullv(build *b){yyjson_mut_val *v=yyjson_mut_null(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *u64v(build *b,uint64_t n){yyjson_mut_val *v=yyjson_mut_uint(b->doc,n);if(!v)b->ok=false;return v;}
static yyjson_mut_val *realv(build *b,double n){yyjson_mut_val *v=yyjson_mut_real(b->doc,n);if(!v)b->ok=false;return v;}
static yyjson_mut_val *stringv(build *b,const char *p,size_t n){yyjson_mut_val *v=yyjson_mut_strncpy(b->doc,p,n);if(!v)b->ok=false;return v;}
static void add(build *b,yyjson_mut_val *o,const char *key,yyjson_mut_val *v){if(!o||!v||!yyjson_mut_obj_add_val(b->doc,o,key,v))b->ok=false;}
static void push(build *b,yyjson_mut_val *a,yyjson_mut_val *v){if(!a||!v||!yyjson_mut_arr_append(a,v))b->ok=false;}
static bool finish(build *b,yyjson_mut_val *root,char **body){
    size_t n=0;
    if(b->ok&&root){yyjson_mut_doc_set_root(b->doc,root);*body=yyjson_mut_write(b->doc,0,&n);}
    yyjson_mut_doc_free(b->doc);
    if(n>OUT_CAP){free(*body);*body=NULL;}
    return *body!=NULL;
}
static yyjson_mut_val *device_rows(build *b,span s,locale_t locale){
    static const char *keys[]={"total_mib","used_mib","free_mib","percent","temperature_c","power_w"};
    yyjson_mut_val *rows=array(b);span l,cols[8];
    while(line(&s,&l)){
        uint64_t index;
        if(!csv8(l,cols)||!integer(cols[0],UINT32_MAX,&index))continue;
        yyjson_mut_val *o=object(b);
        add(b,o,"index",u64v(b,index));add(b,o,"name",stringv(b,(const char*)cols[1].p,cols[1].n));
        for(size_t i=0;i<6U;++i){double v;add(b,o,keys[i],number(cols[i+2U],locale,&v)?realv(b,v):nullv(b));}
        push(b,rows,o);
        if(!b->ok)break;
    }
    return rows;
}
static const char *role_for(uint32_t pid,const vr_resource_role_specimen *roles,size_t count){
    for(size_t i=0;roles&&i<count;++i)if(roles[i].pid==pid)
        return vr_resource_probe_role(roles[i].specimen,roles[i].length);
    return vr_resource_probe_role(NULL,0);
}
static yyjson_mut_val *process_rows(build *b,span s,const vr_resource_role_specimen *roles,size_t count){
    yyjson_mut_val *rows=array(b);span l;size_t taken=0;
    while(taken<64U&&line(&s,&l)){
        ++taken;
        const unsigned char *comma=memchr(l.p,',',l.n);
        if(!comma)continue;
        size_t n=(size_t)(comma-l.p);uint64_t pid,mib;
        if(!integer(trim((span){l.p,n}),UINT32_MAX,&pid)||!integer(trim((span){comma+1,l.n-n-1U}),UINT64_MAX,&mib))continue;
        yyjson_mut_val *o=object(b);const char *role=role_for((uint32_t)pid,roles,count);
        add(b,o,"pid",u64v(b,pid));add(b,o,"used_mib",u64v(b,mib));add(b,o,"role",stringv(b,role,strlen(role)));push(b,rows,o);
        if(!b->ok)break;
    }
    return rows;
}
bool vr_resource_nvidia_project(const unsigned char *gpu,size_t gpu_len,const unsigned char *procs,size_t procs_len,
    const vr_resource_role_specimen *roles,size_t count,char **body){
    if(!body)return false;
    *body=NULL;build b={yyjson_mut_doc_new(NULL),true};if(!b.doc)return false;
    if(!gpu||gpu_len>CSV_CAP||!utf8(gpu,gpu_len))return finish(&b,nullv(&b),body);
    if(count>64U){yyjson_mut_doc_free(b.doc);return false;}
    locale_t locale=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);
    if(!locale){yyjson_mut_doc_free(b.doc);return false;}
    yyjson_mut_val *root=object(&b);
    add(&b,root,"devices",device_rows(&b,(span){gpu,gpu_len},locale));
    span p=procs&&procs_len<=CSV_CAP&&utf8(procs,procs_len)?(span){procs,procs_len}:(span){0};
    add(&b,root,"processes",process_rows(&b,p,roles,count));freelocale(locale);
    return finish(&b,root,body);
}
static bool keyeq(yyjson_val *key,const char *name,size_t n){
    return yyjson_get_len(key)==n&&!memcmp(yyjson_get_str(key),name,n);
}
static yyjson_val *last(yyjson_val *obj,const char *name,size_t n){
    if(!yyjson_is_obj(obj))return NULL;
    yyjson_obj_iter it=yyjson_obj_iter_with(obj);yyjson_val *key,*found=NULL;
    while((key=yyjson_obj_iter_next(&it))!=NULL)if(keyeq(key,name,n))found=yyjson_obj_iter_get_val(key);
    return found;
}
static int keycmp(const entry *a,const entry *b){
    size_t n=a->len<b->len?a->len:b->len;int r=memcmp(a->key,b->key,n);
    if(r)return r;
    return a->len<b->len?-1:a->len>b->len?1:0;
}
static int cmp(const void *ap,const void *bp){
    const entry *a=ap,*b=bp;int r=keycmp(a,b);
    return r?r:a->index<b->index?-1:a->index>b->index?1:0;
}
static yyjson_mut_val *engines(build *b,yyjson_val *root){
    yyjson_val *o=last(root,"engines",7U);
    if(!yyjson_is_obj(o))return nullv(b);
    size_t n=yyjson_obj_size(o);
    if(!n)return nullv(b);
    if(n>PMU_CAP/3U){b->ok=false;return NULL;}
    entry *list=malloc(n*sizeof(*list));if(!list){b->ok=false;return NULL;}
    yyjson_obj_iter it=yyjson_obj_iter_with(o);yyjson_val *key;size_t i=0;
    while((key=yyjson_obj_iter_next(&it))!=NULL){list[i]=(entry){yyjson_get_str(key),yyjson_get_len(key),i,yyjson_obj_iter_get_val(key)};++i;}
    qsort(list,i,sizeof(*list),cmp);
    yyjson_mut_val *arr=array(b);size_t accepted=0;
    for(size_t j=0;j<i;){
        size_t k=j;while(k+1U<i&&!keycmp(&list[j],&list[k+1U]))++k;
        entry *e=&list[k];j=k+1U;
        yyjson_val *unit=last(e->value,"unit",4U),*busy=last(e->value,"busy",4U);
        if(!yyjson_is_str(unit)||yyjson_get_len(unit)!=1U||*yyjson_get_str(unit)!='%'||!yyjson_is_num(busy))continue;
        double p=yyjson_get_num(busy);
        if(!isfinite(p)||p<0.||p>100.)continue;
        yyjson_mut_val *row=object(b);
        add(b,row,"name",stringv(b,e->key,e->len));add(b,row,"percent",realv(b,p));push(b,arr,row);++accepted;
    }
    free(list);
    return accepted?arr:nullv(b);
}
static bool ascii_space(unsigned char c){return c==' '||c=='\t'||c=='\n'||c=='\r'||c=='\f';}
static bool scalar_boundary(unsigned char c){
    return c==' '||c=='\t'||c=='\n'||c=='\r'||c=='"'||c=='['||c==']'||c=='{'||c=='}'||c==','||c==':';
}
/* The original serde_json default depth limit is 127 open containers. */
static bool depth_ok(const unsigned char *s,size_t n,bool complete){
    size_t depth=0;bool quote=false,escape=false;
    for(size_t i=0;i<n;++i){
        unsigned char c=s[i];
        if(quote){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='"')quote=false;}
        else if(c=='"')quote=true;
        else if(c=='{'||c=='['){if(++depth>=128U)return false;}
        else if(c=='}'||c==']'){if(!depth)return false;--depth;}
    }
    return !complete||(!quote&&!depth);
}
vr_resource_pmu_result vr_resource_pmu_feed(vr_resource_pmu_prefix *state,
    const unsigned char *stream,size_t length,char **body){
    if(!body)return VR_PMU_ERROR;
    *body=NULL;
    if(!state||!stream||length>PMU_CAP||length<state->previous_len||
       state->offset>length||state->seen>=2U)return VR_PMU_INVALID;
    state->previous_len=length;
    while(state->seen<2U){
        size_t offset=state->offset;
        while(offset<length&&(ascii_space(stream[offset])||stream[offset]=='['||stream[offset]==','))++offset;
        state->offset=offset;
        if(offset==length)return VR_PMU_MORE;
        yyjson_read_err error;
        /* yyjson leaves the buffer unchanged without READ_INSITU. Rust's
         * stream deserializer similarly retries the remaining prefix. */
        yyjson_doc *doc=yyjson_read_opts((char*)stream+offset,length-offset,YYJSON_READ_STOP_WHEN_DONE,NULL,&error);
        if(!doc){
            if(error.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION)return VR_PMU_ERROR;
            return error.code==YYJSON_READ_ERROR_UNEXPECTED_END&&depth_ok(stream+offset,length-offset,false)
                ?VR_PMU_MORE:VR_PMU_INVALID;
        }
        size_t n=yyjson_doc_get_read_size(doc);
        unsigned char first=stream[offset];
        bool self=first=='['||first=='{'||first=='"';
        if(!n||n>length-offset||!depth_ok(stream+offset,n,true)||
            (!self&&offset+n<length&&!scalar_boundary(stream[offset+n]))){
            yyjson_doc_free(doc);return VR_PMU_INVALID;
        }
        state->offset+=n;
        if(++state->seen==2U){
            build b={yyjson_mut_doc_new(NULL),true};
            if(!b.doc){yyjson_doc_free(doc);return VR_PMU_ERROR;}
            yyjson_mut_val *result=engines(&b,yyjson_doc_get_root(doc));
            yyjson_doc_free(doc);
            return finish(&b,result,body)?VR_PMU_DONE:VR_PMU_ERROR;
        }
        yyjson_doc_free(doc);
    }
    return VR_PMU_INVALID;
}
bool vr_resource_pmu_project(const unsigned char *stream,size_t length,char **body){
    if(!body)return false;
    *body=NULL;vr_resource_pmu_prefix state={0};
    vr_resource_pmu_result status=vr_resource_pmu_feed(&state,stream,length,body);
    if(status==VR_PMU_DONE)return true;
    if(status==VR_PMU_ERROR)return false;
    build b={yyjson_mut_doc_new(NULL),true};if(!b.doc)return false;
    return finish(&b,nullv(&b),body);
}
typedef struct {vr_resource_pmu_prefix state;char *body;} pmu_context;
static vr_resource_probe_stream_step consume_pmu(void *arg,const unsigned char *raw,size_t len){
    pmu_context *ctx=arg;
    vr_resource_pmu_result status=vr_resource_pmu_feed(&ctx->state,raw,len,&ctx->body);
    return status==VR_PMU_MORE?VR_PROBE_STREAM_MORE:
        status==VR_PMU_DONE?VR_PROBE_STREAM_DONE:VR_PROBE_STREAM_REJECT;
}
vr_resource_probe_result vr_resource_pmu_test_sample(const char *bin,const char *ns,
    const char *device,const atomic_bool *cancelled,char **body){
    if(!body)return VR_PROBE_UNAVAILABLE;
    *body=NULL;pmu_context ctx={0};
    vr_resource_probe_result result=vr_resource_probe_test_pmu_stream(bin,ns,device,cancelled,consume_pmu,&ctx);
    if(result==VR_PROBE_OK)*body=ctx.body;else free(ctx.body);
    return result;
}
vr_resource_probe_result vr_resource_pmu_live_sample(const char *device,const atomic_bool *cancelled,char **body){
    if(!body)return VR_PROBE_UNAVAILABLE;
    *body=NULL;pmu_context ctx={0};
    vr_resource_probe_result result=vr_resource_probe_live_pmu_stream(device,cancelled,consume_pmu,&ctx);
    if(result==VR_PROBE_OK)*body=ctx.body;else free(ctx.body);
    return result;
}
