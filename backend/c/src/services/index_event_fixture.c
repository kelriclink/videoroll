#include "videoroll/index_event_fixture.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define MAX_SOURCE 1000U
#define MAX_WIDTH 50U
#define MAX_EVENTS (MAX_WIDTH*8U)
typedef struct {const char *p; size_t n;} span;
typedef struct {size_t s,e,ctx,tries;} window;
typedef struct {yyjson_mut_val *v[MAX_WIDTH];const char *err;bool held;} mapping;
static span string(const yyjson_val *v){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0};
}
static bool eq(span s,const char *lit){return s.p&&s.n==strlen(lit)&&memcmp(s.p,lit,s.n)==0;}
static bool ws(UChar32 c){
    return (c>=9&&c<=13)||c==32||c==0x85||c==0xa0||c==0x1680||
           (c>=0x2000&&c<=0x200a)||c==0x2028||c==0x2029||c==0x202f||c==0x205f||c==0x3000;
}
static span trim(span s){
    if(!s.p)return s;
    size_t first=s.n,last=0;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t b=i; UChar32 c; U8_NEXT((const uint8_t*)s.p,i,(int32_t)s.n,c);
        if(!ws(c)){if(first==s.n)first=(size_t)b;last=(size_t)i;}
    }
    return last?(span){s.p+first,last-first}:(span){s.p,0};
}
static span prefix(span s,size_t chars){
    int32_t i=0;size_t count=0;
    while(i<(int32_t)s.n&&count<chars){
        UChar32 c;U8_NEXT((const uint8_t*)s.p,i,(int32_t)s.n,c);(void)c;++count;
    }
    return (span){s.p,(size_t)i};
}
static bool digits(span s){for(size_t i=0;i<s.n;i++)if(s.p[i]<'0'||s.p[i]>'9')return false;return true;}
static bool index_str(span s,size_t *out){
    if(!s.p||!s.n)return false;
    size_t i=s.p[0]=='+'?1U:0U,v=0;
    if(i==s.n)return false;
    for(;i<s.n;++i){
        if(s.p[i]<'0'||s.p[i]>'9')return false;
        size_t d=(size_t)(s.p[i]-'0');if(v>(SIZE_MAX-d)/10U)return false;v=v*10U+d;
    }
    *out=v;return true;
}
static bool uint_value(const yyjson_val *v,size_t *out){
    if(!yyjson_is_uint(v)||yyjson_get_uint(v)>SIZE_MAX)return false;
    *out=(size_t)yyjson_get_uint(v);return true;
}
/* The virtual JSON domain excludes duplicate object keys, excessive depth/size.
 * The fixture oracle exercises only synthetic, unique-key values. */
static bool qualified(yyjson_val *v,size_t depth,size_t *nodes){
    if(!v||depth>20U||++*nodes>12000U)return false;
    if(yyjson_is_obj(v)){
        size_t i,n;yyjson_val *k,*x;
        if(yyjson_obj_size(v)>256U)return false;
        yyjson_obj_foreach(v,i,n,k,x){
            size_t j,m;yyjson_val *k2,*x2;
            yyjson_obj_foreach(v,j,m,k2,x2){
                (void)x2;if(j>=i)break;
                if(yyjson_get_len(k)==yyjson_get_len(k2)&&
                   !memcmp(yyjson_get_str(k),yyjson_get_str(k2),yyjson_get_len(k)))return false;
            }
            if(!qualified(x,depth+1U,nodes))return false;
        }
    }else if(yyjson_is_arr(v)){
        size_t i,n;yyjson_val *x;
        if(yyjson_arr_size(v)>MAX_EVENTS)return false;
        yyjson_arr_foreach(v,i,n,x)if(!qualified(x,depth+1U,nodes))return false;
    }
    return true;
}
static bool add_row(yyjson_mut_doc *d,mapping *m,size_t start,size_t end,size_t idx,const yyjson_val *text){
    if(idx<=start||idx>end)return true;
    span s=trim(string(text));if(!s.n)return true;
    size_t pos=idx-start-1U;
    if(m->v[pos]){m->err="duplicate idx from Index provider";return false;}
    s=prefix(s,8000U);m->v[pos]=yyjson_mut_strncpy(d,s.p,s.n);
    if(!m->v[pos]){m->held=true;return false;}
    return true;
}
static bool array_row(yyjson_mut_doc *d,mapping *m,size_t s,size_t e,const yyjson_val *row){
    yyjson_val *idx=yyjson_obj_get(row,"idx");size_t i;
    if(!uint_value(idx,&i)&&!index_str(string(idx),&i))return true;
    return add_row(d,m,s,e,i,yyjson_obj_get(row,"text"));
}
static mapping map_value(yyjson_mut_doc *d,yyjson_val *value,size_t s,size_t e){
    mapping m={0};
    if(!yyjson_is_obj(value)){m.err="Index result is not a JSON object";return m;}
    yyjson_val *t=yyjson_obj_get(value,"translations");
    if(yyjson_is_arr(t)){
        size_t i,n;yyjson_val *row;
        yyjson_arr_foreach(t,i,n,row)if(!array_row(d,&m,s,e,row))break;
    }else{
        bool nested=yyjson_is_obj(t);yyjson_val *obj=nested?t:value;
        size_t i,n,rows=0;yyjson_val *k,*v;
        yyjson_obj_foreach(obj,i,n,k,v){
            span key=string(k);if(!nested&&!digits(key))continue;
            ++rows; size_t idx;if(!index_str(key,&idx))continue;
            yyjson_val *tx=yyjson_obj_get(v,"text");
            if(!add_row(d,&m,s,e,idx,tx?tx:v))return m;
        }
        /* Object order cannot affect an observable successful map (unique numeric
           positions), or the common duplicate error. Preserve array order above. */
        if(!nested&&!rows){
            if(yyjson_obj_get(value,"idx")&&yyjson_obj_get(value,"text"))
                (void)array_row(d,&m,s,e,value);
            else if(e-s==1U)
                (void)add_row(d,&m,s,e,s+1U,yyjson_obj_get(value,"translation"));
        }
    }
    return m;
}
static mapping decode(yyjson_mut_doc *d,yyjson_val *envelope,size_t s,size_t e){
    yyjson_val *choices=yyjson_obj_get(envelope,"choices");
    yyjson_val *first=yyjson_is_obj(choices)?yyjson_obj_get(choices,"0"):yyjson_arr_get(choices,0);
    yyjson_val *v=yyjson_obj_get(yyjson_obj_get(first,"message"),"content");
    span raw=trim(string(v));mapping m={0};
    if(!raw.p){m.err="Index response content missing";return m;}
    if(raw.n>=7U&&!memcmp(raw.p,"\x60\x60\x60json",7U)){raw.p+=7U;raw.n-=7U;}
    else if(raw.n>=3U&&!memcmp(raw.p,"\x60\x60\x60",3U)){raw.p+=3U;raw.n-=3U;}
    if(raw.n>=3U&&!memcmp(raw.p+raw.n-3U,"\x60\x60\x60",3U))raw.n-=3U;
    raw=trim(raw);
    yyjson_doc *parsed=yyjson_read(raw.p,raw.n,0);
    if(!parsed){m.err="Index response mapping not valid JSON";return m;}
    size_t nodes=0;
    if(!qualified(yyjson_doc_get_root(parsed),0,&nodes))m.held=true;
    else m=map_value(d,yyjson_doc_get_root(parsed),s,e);
    yyjson_doc_free(parsed);return m;
}
static yyjson_mut_doc *finish(yyjson_mut_doc *d,yyjson_mut_val *o,const char *status,const char *err,yyjson_mut_val *rows){
    yyjson_mut_obj_add_str(d,o,"status",status);
    if(err)yyjson_mut_obj_add_strcpy(d,o,"error",err);
    if(rows)yyjson_mut_obj_add_val(d,o,"rows",rows);
    return d;
}
static yyjson_mut_val *rows_json(yyjson_mut_doc *d,yyjson_mut_val **v,size_t s,size_t e,bool with_index){
    yyjson_mut_val *a=yyjson_mut_arr(d);
    for(size_t i=0;i<e-s;i++)if(v[i]){
        if(with_index){
            yyjson_mut_val *row=yyjson_mut_arr(d);
            yyjson_mut_arr_append(row,yyjson_mut_uint(d,s+i+1U));
            yyjson_mut_arr_append(row,v[i]);yyjson_mut_arr_append(a,row);
        }else yyjson_mut_arr_append(a,v[i]);
    }
    return a;
}
static size_t min(size_t a,size_t b){return a<b?a:b;}
static size_t max(size_t a,size_t b){return a>b?a:b;}
static bool push(window *queue,size_t *tail,window w){
    if(*tail>=MAX_EVENTS+1U)return false;
    queue[(*tail)++]=w;return true;
}
yyjson_mut_doc *vr_index_event_fixture(const yyjson_val *fixture){
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);if(!d)return NULL;
    yyjson_mut_val *o=yyjson_mut_obj(d);yyjson_mut_doc_set_root(d,o);
    size_t nodes=0,s,e,len,ctx; span mode=string(yyjson_obj_get(fixture,"mode"));
    if(!qualified((yyjson_val*)fixture,0,&nodes)||!eq(string(yyjson_obj_get(fixture,"fixture")),"index-fictional-v1")||
       !uint_value(yyjson_obj_get(fixture,"start"),&s)||!uint_value(yyjson_obj_get(fixture,"end"),&e)||
       !uint_value(yyjson_obj_get(fixture,"source_len"),&len)||len>MAX_SOURCE||s>MAX_SOURCE||e>MAX_SOURCE)
        return finish(d,o,"held",NULL,NULL);
    bool queue_mode=eq(mode,"queue");
    if(s>=e||e>len||e-s>MAX_WIDTH)
        return finish(d,o,queue_mode?"invalid":"held",queue_mode?"Index window out of bounds":NULL,NULL);
    if(!queue_mode){
        yyjson_val *v=yyjson_obj_get(fixture,"value");mapping m={0};
        if(eq(mode,"map"))m=map_value(d,v,s,e);
        else if(eq(mode,"decode"))m=decode(d,v,s,e);
        else return finish(d,o,"held",NULL,NULL);
        return m.held?finish(d,o,"held",NULL,NULL):m.err?finish(d,o,"unavailable",m.err,NULL):finish(d,o,"ok",NULL,rows_json(d,m.v,s,e,true));
    }
    yyjson_val *events=yyjson_obj_get(fixture,"events");
    if(!uint_value(yyjson_obj_get(fixture,"context"),&ctx)||!yyjson_is_arr(events))
        return finish(d,o,"held",NULL,NULL);
    yyjson_mut_val *trace=yyjson_mut_arr(d);yyjson_mut_obj_add_val(d,o,"trace",trace);
    window pending[MAX_EVENTS+1U]={{s,e,min(max(ctx,1000U),6000U),0}};
    size_t head=0,tail=1,requests=0,cursor=0;
    yyjson_mut_val *translated[MAX_WIDTH]={0};
    while(head<tail){
        window w=pending[head++];bool all=true;
        for(size_t i=w.s;i<w.e;i++)if(!translated[i-s])all=false;
        if(all)continue;
        if(++requests>(e-s)*8U)return finish(d,o,"unavailable","Index repair budget exhausted",NULL);
        yyjson_val *event=yyjson_arr_get(events,cursor++);
        if(!event)return finish(d,o,"held",NULL,NULL);
        yyjson_mut_val *tr=yyjson_mut_arr(d);yyjson_mut_arr_append(trace,tr);
        yyjson_mut_arr_append(tr,yyjson_mut_uint(d,w.s));yyjson_mut_arr_append(tr,yyjson_mut_uint(d,w.e));
        yyjson_mut_arr_append(tr,yyjson_mut_uint(d,w.ctx));yyjson_mut_arr_append(tr,yyjson_mut_uint(d,w.tries));
        mapping m={0};
        span kind=string(yyjson_obj_get(event,"kind"));
        if(eq(kind,"envelope"))m=decode(d,yyjson_obj_get(event,"value"),w.s,w.e);
        else if(eq(kind,"fictional-error"))m.err="fictional event error";
        else return finish(d,o,"held",NULL,NULL);
        if(m.held)return finish(d,o,"held",NULL,NULL);
        if(!m.err){
            for(size_t i=w.s;i<w.e;i++)if(!translated[i-s])translated[i-s]=m.v[i-w.s];
            for(size_t i=w.s;i<w.e;i++)if(!translated[i-s]){
                window next={i,i+1U,min(w.ctx,3000U),0};
                if(w.e-w.s==1U){
                    if(w.tries>=2U){
                        char msg[100];snprintf(msg,sizeof(msg),"Index failed to translate subtitle %zu",i+1U);
                        return finish(d,o,"unavailable",msg,NULL);
                    }
                    next.tries=w.tries+1U;
                }
                if(!push(pending,&tail,next))return finish(d,o,"held",NULL,NULL);
            }
        }else if(w.e-w.s>1U){
            size_t mid=(w.s+w.e)/2U;
            if(!push(pending,&tail,(window){w.s,mid,min(w.ctx,3000U),w.tries+1U})||
               !push(pending,&tail,(window){mid,w.e,min(w.ctx,3000U),w.tries+1U}))
                return finish(d,o,"held",NULL,NULL);
        }else if(w.tries<2U){
            if(!push(pending,&tail,(window){w.s,w.e,max(w.ctx/2U,1000U),w.tries+1U}))return finish(d,o,"held",NULL,NULL);
        }else return finish(d,o,"unavailable",m.err,NULL);
    }
    for(size_t i=s;i<e;i++)if(!translated[i-s]){
        char msg[100];snprintf(msg,sizeof(msg),"missing Index translation at %zu",i+1U);
        return finish(d,o,"unavailable",msg,NULL);
    }
    return finish(d,o,"ok",NULL,rows_json(d,translated,s,e,false));
}
