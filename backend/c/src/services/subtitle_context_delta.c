#define _GNU_SOURCE
#include "videoroll/subtitle_context_delta.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <unicode/ucasemap.h>
#include <stdlib.h>
#include <string.h>

#define MAP_CAP (32U*9U+64U+32U)
#define CHANGED_CAP (2U*MAP_CAP)
#define MATCH_BUDGET (128U*1024U*1024U)
typedef struct {const char *s;size_t n;} slice;
typedef struct {char *key;size_t key_n,ordinal,count;slice values[4];} entry;
typedef struct {entry rows[MAP_CAP];size_t n;} term_map;
typedef struct {char *s;size_t n;bool latin;} lower_term;

static vr_json_value field(const vr_json_document *doc,vr_json_value row,const char *name) {
    return vr_json_object_get_last_value(doc,row,name);
}
static slice trim_value(const vr_json_document *doc,vr_json_value value) {
    const char *s;size_t n,start,trimmed;
    if (!vr_json_value_is_string(doc,value,&s,&n) ||
        !vr_management_trim_unicode_space(s,n,&start,&trimmed)) return (slice){"",0U};
    return (slice){s+start,trimmed};
}
static slice clean(const vr_json_document *doc,vr_json_value row,const char *name) {
    return trim_value(doc,field(doc,row,name));
}
static bool equal(slice a,slice b) {return a.n==b.n && memcmp(a.s,b.s,a.n)==0;}
static char *lower(UCaseMap *map,slice text,size_t *length) {
    *length=0U;
    if (text.n>(size_t)INT32_MAX) return NULL;
    UErrorCode e=U_ZERO_ERROR;
    int32_t needed=ucasemap_utf8ToLower(map,NULL,0,text.s,(int32_t)text.n,&e);
    if (e!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(e)) return NULL;
    if (needed<0 || needed==INT32_MAX) return NULL;
    char *out=malloc((size_t)needed+1U);
    if (out==NULL) return NULL;
    e=U_ZERO_ERROR;
    int32_t actual=ucasemap_utf8ToLower(map,out,needed+1,text.s,(int32_t)text.n,&e);
    if (U_FAILURE(e) || actual!=needed) {free(out);return NULL;}
    out[actual]='\0';*length=(size_t)actual;return out;
}
static void free_map(term_map *map) {
    for(size_t i=0U;i<map->n;++i) free(map->rows[i].key);
}
static bool add_term(term_map *out,UCaseMap *cm,const char *prefix,
                     const slice *values,size_t count) {
    if (values[0].n==0U) return true;
    if (out->n>=MAP_CAP) return false;
    size_t lower_n,prefix_n=strlen(prefix);
    char *name=lower(cm,values[0],&lower_n);
    if (name==NULL || lower_n>SIZE_MAX-prefix_n-1U) {free(name);return false;}
    char *key=malloc(prefix_n+lower_n+1U);
    if (key==NULL) {free(name);return false;}
    memcpy(key,prefix,prefix_n);memcpy(key+prefix_n,name,lower_n+1U);free(name);
    entry *e=&out->rows[out->n];
    e->key=key;e->key_n=prefix_n+lower_n;e->ordinal=out->n;e->count=count;
    memcpy(e->values,values,count*sizeof(*values));++out->n;
    return true;
}
static int compare_key(const entry *a,const entry *b) {
    size_t common=a->key_n<b->key_n?a->key_n:b->key_n;
    int n=memcmp(a->key,b->key,common);
    if (n!=0) return n;
    return (a->key_n>b->key_n)-(a->key_n<b->key_n);
}
static int compare_entry(const void *left,const void *right) {
    const entry *a=left,*b=right;
    int n=compare_key(a,b);
    return n!=0?n:(a->ordinal>b->ordinal)-(a->ordinal<b->ordinal);
}
static bool map_memory(const vr_json_document *doc,UCaseMap *cm,term_map *map) {
    vr_json_value root=vr_json_root_value(doc);
    vr_json_value chars=field(doc,root,"characters");
    size_t n=vr_json_value_is_array(doc,chars)?vr_json_value_size(doc,chars):0U;
    if (n>32U) return false;
    for(size_t i=0U;i<n;++i) {
        vr_json_value row=vr_json_array_get_value(doc,chars,i);
        slice values[]={clean(doc,row,"name"),clean(doc,row,"target_name"),
                        clean(doc,row,"role"),clean(doc,row,"notes")};
        if (!add_term(map,cm,"character:",values,4U)) return false;
        vr_json_value aliases=field(doc,row,"aliases");
        size_t an=vr_json_value_is_array(doc,aliases)?vr_json_value_size(doc,aliases):0U;
        if (an>8U) return false;
        for(size_t j=0U;j<an;++j) {
            slice av[]={trim_value(doc,vr_json_array_get_value(doc,aliases,j)),values[1]};
            if (!add_term(map,cm,"character-alias:",av,2U)) return false;
        }
    }
    for(size_t section=0U;section<2U;++section) {
        bool terms=section==0U;
        vr_json_value list=field(doc,root,terms?"terminology":"ambiguities");
        n=vr_json_value_is_array(doc,list)?vr_json_value_size(doc,list):0U;
        if (n>(terms?64U:32U)) return false;
        for(size_t i=0U;i<n;++i) {
            vr_json_value row=vr_json_array_get_value(doc,list,i);
            slice values[]={clean(doc,row,terms?"source":"term"),
                            clean(doc,row,terms?"target":"resolution"),clean(doc,row,"meaning")};
            if (!add_term(map,cm,terms?"term:":"ambiguity:",values,terms?3U:2U)) return false;
        }
    }
    qsort(map->rows,map->n,sizeof(entry),compare_entry);
    return true;
}
static const entry *next_last(const term_map *map,size_t *index) {
    if (*index==map->n) return NULL;
    size_t last=(*index)++;
    while (*index<map->n && compare_key(&map->rows[last],&map->rows[*index])==0)
        last=(*index)++;
    return &map->rows[last];
}
static bool same_record(const entry *a,const entry *b) {
    if (a==NULL || b==NULL || a->count!=b->count) return false;
    for(size_t i=0U;i<a->count;++i) if (!equal(a->values[i],b->values[i])) return false;
    return true;
}
static bool append(yyjson_mut_doc *doc,yyjson_mut_val *arr,slice value) {
    yyjson_mut_val *v=yyjson_mut_strncpy(doc,value.s,value.n);
    return v!=NULL && yyjson_mut_arr_append(arr,v);
}
bool vr_subtitle_context_changed_terms(const vr_json_document *before,
                                       const vr_json_document *after,
                                       char **changed_json,vr_error *error) {
    vr_error_clear(error);
    if (changed_json!=NULL) *changed_json=NULL;
    if (changed_json==NULL || before==NULL || after==NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid context delta arguments");return false;
    }
    *changed_json=NULL;
    UErrorCode code=U_ZERO_ERROR;UCaseMap *cm=ucasemap_open("",0,&code);
    term_map a={0},b={0};yyjson_mut_doc *out=NULL;
    if (cm==NULL || U_FAILURE(code) || !map_memory(before,cm,&a) || !map_memory(after,cm,&b)) goto done;
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=out==NULL?NULL:yyjson_mut_arr(out);
    if (arr==NULL) goto done;
    yyjson_mut_doc_set_root(out,arr);
    slice retained[CHANGED_CAP];size_t count=0U,i=0U,j=0U;
    const entry *aa=next_last(&a,&i),*bb=next_last(&b,&j);
    while (aa!=NULL || bb!=NULL) {
        int cmp=aa==NULL?1:bb==NULL?-1:compare_key(aa,bb);
        const entry *chosen=cmp<0?aa:bb;
        bool changed=cmp!=0 || !same_record(aa,bb);
        if (changed && chosen->values[0].n!=0U) {
            bool seen=false;
            for(size_t k=0U;k<count;++k)
                if (equal(retained[k],chosen->values[0])) {seen=true;break;}
            if (!seen) {
                if (count>=CHANGED_CAP || !append(out,arr,chosen->values[0])) goto done;
                retained[count++]=chosen->values[0];
            }
        }
        if (cmp<=0) aa=next_last(&a,&i);
        if (cmp>=0) bb=next_last(&b,&j);
    }
    *changed_json=yyjson_mut_write(out,0U,NULL);
done:
    yyjson_mut_doc_free(out);free_map(&a);free_map(&b);
    if (cm!=NULL) ucasemap_close(cm);
    if (*changed_json!=NULL) return true;
    vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"context delta exceeds normalized memory bounds or allocation failed");
    return false;
}
static bool alnum_ascii(unsigned char c) {
    return (c>='a'&&c<='z')||(c>='0'&&c<='9');
}
static bool latin(const char *s,size_t n) {
    if (n==0U || !alnum_ascii((unsigned char)s[0])) return false;
    for(size_t i=0U;i<n;++i) {
        unsigned char c=(unsigned char)s[i];
        if (!alnum_ascii(c) && c!='_' && c!='.' && c!='+' && c!='-' && c!=' ') return false;
    }
    return true;
}
static bool contains(const char *text,size_t n,const lower_term *term) {
    if (term->n==0U || n==0U || term->n>n) return false;
    size_t cursor=0U;
    while (cursor<=n-term->n) {
        const char *match=memmem(text+cursor,n-cursor,term->s,term->n);
        if (match==NULL) return false;
        size_t pos=(size_t)(match-text),end=pos+term->n;
        if (!term->latin ||
            ((pos==0U || !alnum_ascii((unsigned char)text[pos-1U])) &&
             (end==n || !alnum_ascii((unsigned char)text[end])))) return true;
        /* Rust str::match_indices is non-overlapping. */
        cursor=end;
    }
    return false;
}
typedef struct {
    UCaseMap *cm;lower_term *terms;size_t term_count,index,work;
    yyjson_mut_doc *out;yyjson_mut_val *arr;bool failed,budget;
} row_scan;
static bool scan_row(const vr_json_document *doc,vr_json_value row,size_t index,void *ctx) {
    (void)index;
    row_scan *s=ctx;
    if (!vr_json_value_is_object(doc,row)) return true;
    slice text=clean(doc,row,"text"),secondary=clean(doc,row,"secondary_text");
    if (text.n==0U && secondary.n==0U) return true;
    ++s->index;
    if (text.n==0U) return true; /* secondary-only row counts index. */
    size_t n;char *lowered=lower(s->cm,text,&n);
    if (lowered==NULL) {s->failed=true;return false;}
    bool matched=false;
    for(size_t i=0U;i<s->term_count;++i) {
        if (n>MATCH_BUDGET-s->work || s->terms[i].n>MATCH_BUDGET-s->work-n) {
            s->budget=true;break;
        }
        s->work+=n+s->terms[i].n;
        if (contains(lowered,n,&s->terms[i])) {matched=true;break;}
    }
    free(lowered);
    if (s->budget) return false;
    if (matched) {
        yyjson_mut_val *v=yyjson_mut_uint(s->out,(uint64_t)s->index);
        if (v==NULL || !yyjson_mut_arr_append(s->arr,v)) {s->failed=true;return false;}
    }
    return true;
}
bool vr_subtitle_context_affected_indices(const vr_json_document *changed_terms,
                                          const vr_json_document *segments,
                                          char **indices_json,vr_error *error) {
    vr_error_clear(error);
    if (indices_json!=NULL) *indices_json=NULL;
    if (indices_json==NULL || changed_terms==NULL) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid context affected indices arguments");return false;
    }
    *indices_json=NULL;
    UErrorCode code=U_ZERO_ERROR;UCaseMap *cm=ucasemap_open("",0,&code);
    yyjson_mut_doc *out=NULL;lower_term terms[CHANGED_CAP]={0};
    vr_json_value root=vr_json_root_value(changed_terms);
    size_t count=vr_json_value_size(changed_terms,root),used=0U;
    bool budget=false;
    if (cm==NULL || U_FAILURE(code) || !vr_json_value_is_array(changed_terms,root) || count>CHANGED_CAP) goto done;
    for(size_t i=0U;i<count;++i) {
        slice value=trim_value(changed_terms,vr_json_array_get_value(changed_terms,root,i));
        if (value.n==0U) continue;
        terms[used].s=lower(cm,value,&terms[used].n);
        if (terms[used].s==NULL) goto done;
        terms[used].latin=latin(terms[used].s,terms[used].n);++used;
    }
    out=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=out==NULL?NULL:yyjson_mut_arr(out);
    if (arr==NULL) goto done;
    yyjson_mut_doc_set_root(out,arr);
    vr_json_value rows=vr_json_root_value(segments);
    if (used!=0U && vr_json_value_is_array(segments,rows)) {
        row_scan scan={cm,terms,used,0U,0U,out,arr,false,false};
        (void)vr_json_array_visit(segments,rows,scan_row,&scan);
        budget=scan.budget;
        if (scan.failed || budget) goto done;
    }
    *indices_json=yyjson_mut_write(out,0U,NULL);
done:
    yyjson_mut_doc_free(out);
    for(size_t i=0U;i<used;++i) free(terms[i].s);
    if (cm!=NULL) ucasemap_close(cm);
    if (*indices_json!=NULL) return true;
    vr_error_set(error,budget?VR_ERROR_UNAVAILABLE:VR_ERROR_INVALID_ARGUMENT,
        budget?"context affected indices exceed work budget":"context affected indices invalid or allocation failed");
    return false;
}
