#define _POSIX_C_SOURCE 200809L
#include "videoroll/translation_batch.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define MAX_ROWS 1024U
#define MAX_CHARS 6000U
#define MAX_CONTENT (16U*1024U*1024U)

struct vr_translation_adaptive {
    vr_translation_range *queue;
    size_t count,capacity,rows,preferred,remaining;
    vr_translation_range active;
    bool has_active,auto_shrink,failed;
};
static bool fail(vr_error *e,vr_error_code code,const char *message){
    vr_error_set(e,code,"%s",message);return false;
}
static bool trim(const char **s,size_t *n){
    size_t start,len;
    if(!vr_management_trim_unicode_space(*s,*n,&start,&len))return false;
    *s+=start;*n=len;return true;
}
static bool valid_utf8(const char *s,size_t n){
    if(n>INT32_MAX)return false;
    int32_t i=0;
    while(i<(int32_t)n){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
static bool starts(const char *s,size_t n,const char *prefix){
    size_t len=strlen(prefix);return n>=len&&!memcmp(s,prefix,len);
}
static const char *find(const char *s,size_t n,const char *needle){
    size_t len=strlen(needle);
    if(len>n)return NULL;
    for(size_t i=0;i<=n-len;i++)if(!memcmp(s+i,needle,len))return s+i;
    return NULL;
}
yyjson_doc *vr_translation_response_object(const char *content,size_t n,vr_error *e){
    vr_json_document *source=NULL;
    char *canonical=NULL;size_t cn=0;
    yyjson_doc *out=NULL;
    if(!content||n>MAX_CONTENT||!valid_utf8(content,n)||!trim(&content,&n))goto invalid;
    while(n>=3U&&!memcmp(content,"\xef\xbb\xbf",3U)){content+=3U;n-=3U;}
    if(!trim(&content,&n))goto invalid;
    if(starts(content,n,"<think>")){
        const char *end=find(content,n,"</think>");
        if(end){size_t drop=(size_t)(end-content)+8U;content+=drop;n-=drop;if(!trim(&content,&n))goto invalid;}
    }
    size_t prefix=starts(content,n,"\x60\x60\x60json")||starts(content,n,"\x60\x60\x60JSON")?7U:starts(content,n,"\x60\x60\x60")?3U:0U;
    if(prefix){
        const char *body=content+prefix;size_t len=n-prefix;
        if(!trim(&body,&len))goto invalid;
        if(len>=3U&&!memcmp(body+len-3U,"\x60\x60\x60",3U)){
            len-=3U;if(!trim(&body,&len))goto invalid;
            content=body;n=len;
        }
    }
    if(!vr_json_parse(content,n,MAX_CONTENT,&source,e)||
       !vr_json_root_is_object(source)||
       !vr_json_write_canonical(source,MAX_CONTENT,&canonical,&cn,e))goto invalid;
    out=yyjson_read(canonical,cn,0);
    if(!out)goto invalid;
    goto done;
invalid:
    if(e->code!=VR_ERROR_OUT_OF_MEMORY)fail(e,VR_ERROR_UNAVAILABLE,"translation is not a JSON object");
done:
    free(canonical);vr_json_document_free(source);return out;
}
static bool copy_row(vr_translation_row *row,const char *s,size_t n,vr_error *e){
    char *copy=malloc(n+1U);
    if(!copy)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation row");
    if(n)memcpy(copy,s,n);
    copy[n]=0;free(row->text);row->text=copy;row->length=n;return true;
}
static bool trimmed_row(vr_translation_row *row,const char *s,size_t n,vr_error *e){
    if(!trim(&s,&n)||n>INT32_MAX)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation row text");
    int32_t i=0;size_t count=0;
    while(i<(int32_t)n&&count<MAX_CHARS){
        UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);
        if(cp<0)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation row text");
        count++;
    }
    return copy_row(row,s,(size_t)i,e);
}
void vr_translation_rows_clear(vr_translation_rows *rows){
    if(!rows)return;
    for(size_t i=0;i<rows->count;i++)free(rows->rows[i].text);
    free(rows->rows);memset(rows,0,sizeof(*rows));
}
static bool alloc_rows(vr_translation_rows *rows,size_t count,vr_error *e){
    memset(rows,0,sizeof(*rows));
    if(count>MAX_ROWS)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation row count exceeds budget");
    if(count){
        rows->rows=calloc(count,sizeof(*rows->rows));
        if(!rows->rows)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation rows");
    }
    rows->count=count;return true;
}
static bool valid_rows(const vr_translation_rows *rows){
    return rows&&rows->count<=MAX_ROWS&&(!rows->count||rows->rows);
}
bool vr_translation_parse(const char *content,size_t n,size_t count,vr_translation_rows *rows,yyjson_doc **parsed,vr_error *e){
    memset(rows,0,sizeof(*rows));if(parsed)*parsed=NULL;vr_error_clear(e);
    if(count>MAX_ROWS)return fail(e,VR_ERROR_INVALID_ARGUMENT,"translation row count exceeds budget");
    yyjson_doc *doc=vr_translation_response_object(content,n,e);
    if(!doc)return false;
    bool ok=false;
    yyjson_val *items=yyjson_obj_get(yyjson_doc_get_root(doc),"items");
    if(!yyjson_is_arr(items)){fail(e,VR_ERROR_UNAVAILABLE,"translation item mapping absent");goto done;}
    if(yyjson_arr_size(items)>count){fail(e,VR_ERROR_UNAVAILABLE,"translation output count mismatch");goto done;}
    if(!alloc_rows(rows,count,e))goto done;
    bool seen[MAX_ROWS]={0};size_t i,m;yyjson_val *item;
    yyjson_arr_foreach(items,i,m,item){
        yyjson_val *id=yyjson_obj_get(item,"i"),*text=yyjson_obj_get(item,"text");
        if(!yyjson_is_uint(id)||yyjson_get_uint(id)>=count){fail(e,VR_ERROR_UNAVAILABLE,"translation mapping index absent or out of range");goto done;}
        size_t index=(size_t)yyjson_get_uint(id);
        if(seen[index]){fail(e,VR_ERROR_UNAVAILABLE,"translation mapping has duplicate IDs");goto done;}
        seen[index]=true;
        if(yyjson_is_str(text)&&!trimmed_row(&rows->rows[index],yyjson_get_str(text),yyjson_get_len(text),e))goto done;
    }
    ok=true;
done:
    if(!ok)vr_translation_rows_clear(rows);
    if(ok&&parsed)*parsed=doc;else yyjson_doc_free(doc);
    return ok;
}
static bool equal_string(yyjson_val *v,const char *s){
    return yyjson_is_str(v)&&yyjson_get_len(v)==strlen(s)&&!memcmp(yyjson_get_str(v),s,strlen(s));
}
bool vr_translation_repair(const char *content,size_t n,const vr_translation_rows *draft,yyjson_val *issues,
                           vr_translation_rows *out,vr_error *e){
    memset(out,0,sizeof(*out));vr_error_clear(e);
    if(!valid_rows(draft)||!yyjson_is_arr(issues))return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation repair request");
    if(!alloc_rows(out,draft->count,e))return false;
    bool ok=false;yyjson_doc *doc=NULL;
    for(size_t i=0;i<draft->count;i++){
        const vr_translation_row *row=&draft->rows[i];
        if(row->length>MAX_CHARS*4U||(!row->text&&row->length)||!valid_utf8(row->text?row->text:"",row->length)){
            fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation draft row");goto done;
        }
        if(!copy_row(&out->rows[i],row->text?row->text:"",row->length,e))goto done;
    }
    bool affected[MAX_ROWS]={0},seen[MAX_ROWS]={0},only_missing=true;
    size_t total=0,i,m;yyjson_val *issue;
    yyjson_arr_foreach(issues,i,m,issue){
        yyjson_val *type=yyjson_obj_get(issue,"type"),*index=yyjson_obj_get(issue,"idx");
        if(!equal_string(type,"missing_translation"))only_missing=false;
        if(equal_string(type,"number_mismatch")||!yyjson_is_uint(index))continue;
        uint64_t id=yyjson_get_uint(index);
        if(!id||id>draft->count)continue;
        size_t j=(size_t)id-1U;
        if(!affected[j]){affected[j]=true;total++;}
    }
    if(!total){ok=true;goto done;}
    if(!content){fail(e,VR_ERROR_UNAVAILABLE,"translation repair content missing");goto done;}
    doc=vr_translation_response_object(content,n,e);
    if(!doc)goto done;
    yyjson_val *items=yyjson_obj_get(yyjson_doc_get_root(doc),"items"),*item;
    if(!yyjson_is_arr(items)){fail(e,VR_ERROR_UNAVAILABLE,"translation repair mapping absent");goto done;}
    size_t recovered=0;
    yyjson_arr_foreach(items,i,m,item){
        yyjson_val *id=yyjson_obj_get(item,"i"),*text=yyjson_obj_get(item,"text");
        if(!yyjson_is_uint(id)||yyjson_get_uint(id)>=draft->count){fail(e,VR_ERROR_UNAVAILABLE,"invalid translation repair index");goto done;}
        size_t j=(size_t)yyjson_get_uint(id);
        const char *value=yyjson_is_str(text)?yyjson_get_str(text):"";size_t len=yyjson_is_str(text)?yyjson_get_len(text):0;
        if(!trim(&value,&len)||!affected[j]||seen[j]||!len){
            fail(e,VR_ERROR_UNAVAILABLE,"translation repair returned unexpected or duplicate row");goto done;
        }
        seen[j]=true;recovered++;
        if(!trimmed_row(&out->rows[j],value,len,e))goto done;
    }
    if(recovered!=total&&!only_missing){fail(e,VR_ERROR_UNAVAILABLE,"translation repair omitted rows");goto done;}
    ok=true;
done:
    yyjson_doc_free(doc);if(!ok)vr_translation_rows_clear(out);return ok;
}
bool vr_translation_context_eligible(const vr_translation_rows *rows){
    if(!valid_rows(rows))return false;
    for(size_t i=0;i<rows->count;i++){
        const vr_translation_row *r=&rows->rows[i];
        const char *s=r->text?r->text:"";size_t n=r->length;
        if((!r->text&&n)||!trim(&s,&n)||!n)return false;
    }
    return true;
}
bool vr_translation_missing_runs(const vr_translation_rows *rows,size_t start,size_t end,
                                 vr_translation_range **runs,size_t *count,vr_error *e){
    *runs=NULL;*count=0;
    if(!valid_rows(rows)||start>end||end>rows->count)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation row interval");
    if(start==end)return true;
    vr_translation_range *out=malloc((end-start)*sizeof(*out));
    if(!out)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate missing translation runs");
    for(size_t i=start;i<end;){
        if(rows->rows[i].length){i++;continue;}
        size_t a=i++;
        while(i<end&&!rows->rows[i].length)i++;
        out[(*count)++]=(vr_translation_range){a,i};
    }
    *runs=out;return true;
}
static bool push_front(vr_translation_adaptive *p,vr_translation_range range){
    if(p->count>=p->capacity)return false;
    memmove(p->queue+1,p->queue,p->count*sizeof(*p->queue));p->queue[0]=range;p->count++;return true;
}
bool vr_translation_adaptive_start(const vr_translation_rows *rows,size_t preferred,bool auto_shrink,
                                   vr_translation_adaptive **out,vr_error *e){
    *out=NULL;
    if(!valid_rows(rows))return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation rows");
    vr_translation_adaptive *p=calloc(1,sizeof(*p));
    if(!p)return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation plan");
    p->capacity=rows->count?rows->count:1U;p->rows=rows->count;p->preferred=preferred;
    p->remaining=rows->count?rows->count*4U:1U;p->auto_shrink=auto_shrink;
    vr_translation_range *missing=NULL;size_t count=0;
    p->queue=calloc(p->capacity,sizeof(*p->queue));
    if(!p->queue||!vr_translation_missing_runs(rows,0,rows->count,&missing,&count,e)){
        free(missing);vr_translation_adaptive_free(p);return fail(e,VR_ERROR_OUT_OF_MEMORY,"unable to allocate translation plan");
    }
    if(count)memcpy(p->queue,missing,count*sizeof(*missing));
    free(missing);p->count=count;*out=p;return true;
}
static bool plan_rows(vr_translation_adaptive *p,const vr_translation_rows *rows){
    return p&&!p->failed&&valid_rows(rows)&&p->rows==rows->count;
}
vr_translation_plan_status vr_translation_adaptive_next(vr_translation_adaptive *p,const vr_translation_rows *rows,
                                                        vr_translation_range *range,vr_error *e){
    if(!plan_rows(p,rows)||!range||p->has_active){fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation plan transition");return VR_TRANSLATION_PLAN_ERROR;}
    if(!p->count){
        for(size_t i=0;i<rows->count;i++)if(!rows->rows[i].length){p->failed=true;fail(e,VR_ERROR_UNAVAILABLE,"translation still missing rows");return VR_TRANSLATION_PLAN_ERROR;}
        return VR_TRANSLATION_PLAN_DONE;
    }
    if(!p->remaining){p->failed=true;fail(e,VR_ERROR_UNAVAILABLE,"translation subdivision budget exhausted");return VR_TRANSLATION_PLAN_ERROR;}
    vr_translation_range r=p->queue[0];p->count--;memmove(p->queue,p->queue+1,p->count*sizeof(*p->queue));
    size_t cap=p->preferred?p->preferred:1U;
    if(cap<r.end-r.start){
        if(!push_front(p,(vr_translation_range){r.start+cap,r.end}))goto capacity;
        r.end=r.start+cap;
    }
    p->active=r;p->has_active=true;p->remaining--;*range=r;return VR_TRANSLATION_PLAN_READY;
capacity:
    p->failed=true;fail(e,VR_ERROR_INTERNAL,"translation plan interval capacity exceeded");return VR_TRANSLATION_PLAN_ERROR;
}
bool vr_translation_adaptive_after_error(vr_translation_adaptive *p,bool recoverable,vr_error *e){
    if(!p||p->failed||!p->has_active)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation plan transition");
    vr_translation_range r=p->active;p->has_active=false;
    if(!p->auto_shrink||!recoverable||r.end-r.start<=1U){p->failed=true;return fail(e,VR_ERROR_UNAVAILABLE,"translation batch failed without subdivision");}
    size_t mid=r.start+(r.end-r.start)/2U;
    if(mid-r.start<p->preferred)p->preferred=mid-r.start;
    if(!push_front(p,(vr_translation_range){mid,r.end})||!push_front(p,(vr_translation_range){r.start,mid})){
        p->failed=true;return fail(e,VR_ERROR_INTERNAL,"translation plan interval capacity exceeded");
    }
    return true;
}
bool vr_translation_adaptive_after_repair(vr_translation_adaptive *p,const vr_translation_rows *rows,vr_error *e){
    if(!plan_rows(p,rows)||!p->has_active)return fail(e,VR_ERROR_INVALID_ARGUMENT,"invalid translation plan transition");
    vr_translation_range r=p->active;p->has_active=false;
    vr_translation_range *runs=NULL;size_t count=0;
    if(!vr_translation_missing_runs(rows,r.start,r.end,&runs,&count,e)){p->failed=true;return false;}
    bool ok=false;
    if(count&&!p->auto_shrink){fail(e,VR_ERROR_UNAVAILABLE,"translation rows missing; automatic batch reduction disabled");goto done;}
    for(size_t i=count;i>0;i--){
        vr_translation_range q=runs[i-1U];
        if(q.start==r.start&&q.end==r.end){
            if(q.end-q.start==1U){fail(e,VR_ERROR_UNAVAILABLE,"single subtitle still missing after targeted repair");goto done;}
            size_t mid=q.start+(q.end-q.start)/2U;
            if(!push_front(p,(vr_translation_range){mid,q.end})||!push_front(p,(vr_translation_range){q.start,mid}))goto capacity;
        }else if(!push_front(p,q))goto capacity;
    }
    ok=true;goto done;
capacity:
    fail(e,VR_ERROR_INTERNAL,"translation plan interval capacity exceeded");
done:
    free(runs);if(!ok)p->failed=true;return ok;
}
size_t vr_translation_adaptive_width(const vr_translation_adaptive *p){return p?p->preferred:0;}
void vr_translation_adaptive_free(vr_translation_adaptive *p){if(p){free(p->queue);free(p);}}
