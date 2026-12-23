#define _GNU_SOURCE
#include "videoroll/system_resource_local.h"
#include "yyjson.h"
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

#define PROC_CAP (512U*1024U)
#define SMALL_CAP 4096U
#define DF_CAP (128U*1024U)
typedef struct {const char *p;size_t n;} span;
typedef struct {yyjson_mut_doc *doc;bool ok;} builder;
typedef struct {uint64_t total,idle;} cpu_counters;
typedef struct {uint64_t total,used,available;} memory_counters;

static bool text_view(const char *s,size_t cap,span *out){
    if(!s)return false;
    size_t n=strnlen(s,cap+1U);
    if(n>cap)return false;
    for(int32_t i=0;i<(int32_t)n;){
        UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return false;
    }
    *out=(span){s,n};return true;
}
static bool next_token(span *s,span *out){
    int32_t i=0,left=-1,right=0;
    while(i<(int32_t)s->n){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t*)s->p,i,(int32_t)s->n,cp);
        if(cp<0)return false;
        if(u_isUWhiteSpace(cp)){if(left>=0){i=start;break;}continue;}
        if(left<0)left=start;
        right=i;
    }
    if(left<0)return false;
    *out=(span){s->p+left,(size_t)(right-left)};
    s->p+=i;s->n-=(size_t)i;return true;
}
static bool next_line(span *s,span *line){
    if(!s->n)return false;
    const char *nl=memchr(s->p,'\n',s->n);
    size_t length=nl?(size_t)(nl-s->p):s->n;
    *line=(span){s->p,length};
    if(nl&&length&&line->p[length-1U]=='\r')--line->n;
    size_t consumed=length+(nl?1U:0U);s->p+=consumed;s->n-=consumed;return true;
}
static bool equals(span s,const char *x){size_t len=strlen(x);return s.n==len&&!memcmp(s.p,x,len);}
static bool parse_u64(span tok,uint64_t *out){
    size_t i=tok.n&&tok.p[0]=='+'?1U:0U;
    if(i==tok.n)return false;
    uint64_t value=0;
    for(;i<tok.n;++i){
        unsigned char c=(unsigned char)tok.p[i];
        if(c<'0'||c>'9')return false;
        uint64_t digit=(uint64_t)(c-'0');
        if(value>(UINT64_MAX-digit)/10U)return false;
        value=value*10U+digit;
    }
    *out=value;return true;
}
static bool trimmed_u64(const char *raw,uint64_t *out){
    span s,t,extra;
    return text_view(raw,SMALL_CAP,&s)&&next_token(&s,&t)&&!next_token(&s,&extra)&&parse_u64(t,out);
}
static bool checked_add(uint64_t a,uint64_t b,uint64_t *x){if(a>UINT64_MAX-b)return false;*x=a+b;return true;}
static bool parse_cpu(const char *raw,cpu_counters *out){
    span s,line,t;
    if(!text_view(raw,PROC_CAP,&s)||!next_line(&s,&line)||!next_token(&line,&t)||!equals(t,"cpu"))return false;
    uint64_t values[10]={0},total=0,idle;size_t n=0;
    while(n<10U&&next_token(&line,&t)){if(!parse_u64(t,&values[n]))return false;++n;}
    if(n<4U)return false;
    for(size_t i=0;i<n&&i<8U;++i)if(!checked_add(total,values[i],&total))return false;
    if(!checked_add(values[3],values[4],&idle))return false;
    *out=(cpu_counters){total,idle};return true;
}
bool vr_resource_local_cpu_valid(const char *raw){
    cpu_counters value;return parse_cpu(raw,&value);
}
static bool percent_cpu(const char *start,const char *end,double *out){
    cpu_counters a,b;
    if(!parse_cpu(start,&a)||!parse_cpu(end,&b)||b.total<a.total||b.idle<a.idle)return false;
    uint64_t total=b.total-a.total,idle=b.idle-a.idle;
    if(!total||idle>total)return false;
    *out=(double)(total-idle)*100.0/(double)total;return true;
}
static memory_counters parse_memory(const char *raw){
    span s,line;uint64_t total=0,available=0;bool t=false,a=false;
    if(!text_view(raw,PROC_CAP,&s))return (memory_counters){0};
    while(next_line(&s,&line)){
        const char *colon=memchr(line.p,':',line.n);if(!colon)continue;
        span key={line.p,(size_t)(colon-line.p)},rest={colon+1,line.n-key.n-1U},tok;
        uint64_t n;
        if(!next_token(&rest,&tok)||!parse_u64(tok,&n))continue;
        n=n>UINT64_MAX/1024U?UINT64_MAX:n*1024U;
        if(equals(key,"MemTotal")){total=n;t=true;}
        if(equals(key,"MemAvailable")){available=n;a=true;}
    }
    if(!t||!a||!total||available>total)return (memory_counters){0};
    return (memory_counters){total,total-available,available};
}
static bool cgroup_memory(const char *max,const char *current,bool v1,memory_counters *out){
    uint64_t total,used;
    if(!trimmed_u64(max,&total)||!trimmed_u64(current,&used)||!total||(v1&&total>=(UINT64_C(1)<<60U)))return false;
    if(used>total)used=total;
    *out=(memory_counters){total,used,total-used};return true;
}
bool vr_resource_local_cgroup_v2_valid(const char *max,const char *current){
    memory_counters m;return cgroup_memory(max,current,false,&m);
}
static bool cpu_v2_quota(const char *raw,uint64_t *quota,uint64_t *period){
    span s,a,b;return text_view(raw,SMALL_CAP,&s)&&next_token(&s,&a)&&next_token(&s,&b)&&
                     parse_u64(a,quota)&&parse_u64(b,period);
}
bool vr_resource_local_cpu_v2_quota_valid(const char *raw){
    uint64_t q,p;return cpu_v2_quota(raw,&q,&p);
}
static uint64_t core_count(const vr_resource_local_input *in){
    uint64_t quota=0,period=0;
    bool found=cpu_v2_quota(in->cpu_v2_max,&quota,&period);
    if(!found)found=trimmed_u64(in->cpu_v1_quota,&quota)&&trimmed_u64(in->cpu_v1_period,&period);
    if(found&&quota&&period){
        uint64_t q=quota/period;if(!q)q=1;
        uint64_t cores=in->parallelism?in->parallelism:1U;
        return cores<q?cores:q;
    }
    return in->parallelism;
}
static bool decimal_char(char c){return c>='0'&&c<='9';}
static bool float_syntax(const char *s){
    if(*s=='+'||*s=='-')++s;
    if(!strcasecmp(s,"nan")||!strcasecmp(s,"inf")||!strcasecmp(s,"infinity"))return true;
    bool digit=false;while(decimal_char(*s)){digit=true;++s;}
    if(*s=='.'){++s;while(decimal_char(*s)){digit=true;++s;}}
    if(!digit)return false;
    if(*s=='e'||*s=='E'){++s;if(*s=='+'||*s=='-')++s;if(!decimal_char(*s))return false;while(decimal_char(*s))++s;}
    return !*s;
}
static bool load_values(const char *raw,double values[3]){
    span s,t;
    if(!text_view(raw,SMALL_CAP,&s))return false;
    locale_t loc=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);
    if(!loc)return false;
    bool okay=false;
    for(size_t i=0;i<3U;++i){
        char token[128],*end=NULL;
        if(!next_token(&s,&t)||t.n>=sizeof(token))goto done;
        memcpy(token,t.p,t.n);token[t.n]=0;
        if(!float_syntax(token))goto done;
        values[i]=strtod_l(token,&end,loc);if(!end||*end)goto done;
    }
    okay=true;
done:
    freelocale(loc);return okay;
}
static yyjson_mut_val *obj(builder *b){yyjson_mut_val *v=yyjson_mut_obj(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *arr(builder *b){yyjson_mut_val *v=yyjson_mut_arr(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *nullv(builder *b){yyjson_mut_val *v=yyjson_mut_null(b->doc);if(!v)b->ok=false;return v;}
static yyjson_mut_val *uintv(builder *b,uint64_t n){yyjson_mut_val *v=yyjson_mut_uint(b->doc,n);if(!v)b->ok=false;return v;}
static yyjson_mut_val *realv(builder *b,double n){if(!isfinite(n))return nullv(b);yyjson_mut_val *v=yyjson_mut_real(b->doc,n);if(!v)b->ok=false;return v;}
static void add(builder *b,yyjson_mut_val *o,const char *key,yyjson_mut_val *v){
    if(!o||!v||!yyjson_mut_obj_add_val(b->doc,o,key,v))b->ok=false;
}
static void push(builder *b,yyjson_mut_val *a,yyjson_mut_val *v){if(!a||!v||!yyjson_mut_arr_append(a,v))b->ok=false;}
static yyjson_mut_val *mem_view(builder *b,memory_counters m){
    yyjson_mut_val *o=obj(b);
    add(b,o,"total_bytes",uintv(b,m.total));add(b,o,"used_bytes",uintv(b,m.used));add(b,o,"available_bytes",uintv(b,m.available));
    add(b,o,"percent",m.total?realv(b,(double)m.used*100.0/(double)m.total):nullv(b));return o;
}
static yyjson_mut_val *kib(builder *b,span t){
    uint64_t n;return parse_u64(t,&n)&&n<=UINT64_MAX/1024U?uintv(b,n*1024U):nullv(b);
}
static yyjson_mut_val *disk(builder *b,const char *raw,const char *path){
    span s,line={0},next,p,tokens[6];
    if(!text_view(raw,DF_CAP,&s)||!text_view(path,SMALL_CAP,&p))return nullv(b);
    while(next_line(&s,&next))line=next;
    for(size_t i=0;i<6U;++i)if(!next_token(&line,&tokens[i]))return nullv(b);
    yyjson_mut_val *o=obj(b);yyjson_mut_val *pv=yyjson_mut_strncpy(b->doc,p.p,p.n);
    add(b,o,"path",pv);add(b,o,"total_bytes",kib(b,tokens[1]));add(b,o,"used_bytes",kib(b,tokens[2]));add(b,o,"available_bytes",kib(b,tokens[3]));
    span pct=tokens[4];while(pct.n&&pct.p[pct.n-1U]=='%')--pct.n;
    uint64_t n;add(b,o,"percent",parse_u64(pct,&n)&&n<=UINT32_MAX?uintv(b,n):nullv(b));return o;
}
bool vr_resource_local_json(const vr_resource_local_input *in,char **body){
    if(!body)return false;
    *body=NULL;if(!in)return false;
    builder b={yyjson_mut_doc_new(NULL),true};if(!b.doc)return false;
    yyjson_mut_val *root=obj(&b),*cpu=obj(&b),*disks=arr(&b);double pct,load[3];memory_counters m;
    add(&b,cpu,"percent",percent_cpu(in->cpu_start,in->cpu_end,&pct)?realv(&b,pct):nullv(&b));
    add(&b,cpu,"cores",uintv(&b,core_count(in)));
    if(load_values(in->loadavg,load)){yyjson_mut_val *a=arr(&b);for(size_t i=0;i<3U;++i)push(&b,a,realv(&b,load[i]));add(&b,cpu,"load_average",a);}
    else add(&b,cpu,"load_average",nullv(&b));
    add(&b,root,"cpu",cpu);add(&b,root,"memory",mem_view(&b,parse_memory(in->meminfo)));
    bool cg=cgroup_memory(in->mem_v2_max,in->mem_v2_current,false,&m)||cgroup_memory(in->mem_v1_max,in->mem_v1_current,true,&m);
    add(&b,root,"cgroup_memory",cg?mem_view(&b,m):nullv(&b));
    push(&b,disks,disk(&b,in->df_root,"/"));push(&b,disks,disk(&b,in->df_media,in->media_path));add(&b,root,"disks",disks);
    if(b.ok&&root){yyjson_mut_doc_set_root(b.doc,root);*body=yyjson_mut_write(b.doc,0,NULL);}
    yyjson_mut_doc_free(b.doc);return *body!=NULL;
}
