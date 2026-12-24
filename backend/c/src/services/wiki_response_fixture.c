#include "videoroll/wiki_response_fixture.h"
#include "videoroll/management.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#define INPUT_BYTES (1024U*1024U)
#define ROWS 20U
typedef struct {const char *s;size_t n;} span;
typedef struct {uint64_t rank,id; span title; char *snippet;size_t snippet_size;} evidence;
static bool field(yyjson_val *row,const char *key,yyjson_val **value){
    *value=NULL;
    if(!yyjson_is_obj(row))return true;
    if(yyjson_obj_size(row)>256U)return false;
    size_t i,max,n=strlen(key);yyjson_val *k,*v;
    yyjson_obj_foreach(row,i,max,k,v){
        if(yyjson_get_len(k)==n&&!memcmp(yyjson_get_str(k),key,n))*value=v;
    }
    return true;
}
static span text(yyjson_val *v){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){"",0U};
}
static bool get_uint(yyjson_val *v,uint64_t *out){
    if(yyjson_is_uint(v)){*out=yyjson_get_uint(v);return true;}
    if(yyjson_is_sint(v)&&yyjson_get_sint(v)>=0){*out=(uint64_t)yyjson_get_sint(v);return true;}
    return false;
}
static bool qualified(span s,size_t *budget){
    if(!s.s||s.n>INPUT_BYTES-*budget)return false;
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if(cp<0||u_charType(cp)==U_UNASSIGNED)return false;
    }
    *budget+=s.n;return true;
}
static bool title(span *s){
    size_t start,n;
    if(!vr_management_trim_unicode_space(s->s,s->n,&start,&n))return false;
    s->s+=start;s->n=n;
    int32_t i=0;size_t chars=0U;
    while(i<(int32_t)s->n&&chars<200U){
        UChar32 cp;U8_NEXT((const uint8_t *)s->s,i,(int32_t)s->n,cp);++chars;
    }
    s->n=(size_t)i;return true;
}
static bool snippet(span s,char **out,size_t *size){
    *out=NULL;*size=0U;
    /* At most 1200 Unicode scalars; materialize only capped normalized
     * prefix, preserving a separator at scalar 1200 if source continues. */
    char *p=malloc(4801U);if(!p)return false;
    size_t used=0U,chars=0U;bool pending=false;
    for(int32_t i=0;i<(int32_t)s.n&&chars<1200U;){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if(u_isUWhiteSpace(cp)){pending=used!=0U;continue;}
        if(pending){p[used++]=' ';pending=false;if(++chars==1200U)break;}
        size_t width=(size_t)(i-start);memcpy(p+used,s.s+start,width);used+=width;++chars;
    }
    p[used]=0;*out=p;*size=used;return true;
}
static bool after(const evidence *a,const evidence *b){return a->rank>b->rank||(a->rank==b->rank&&a->id>b->id);}
static bool append(yyjson_mut_doc *d,yyjson_mut_val *arr,const evidence *row){
    char url[80];int n=snprintf(url,sizeof(url),"https://en.wikipedia.org/?curid=%" PRIu64,row->id);
    yyjson_mut_val *v=yyjson_mut_obj(d);
    return n>0&&(size_t)n<sizeof(url)&&v&&
        yyjson_mut_obj_add_val(d,v,"title",yyjson_mut_strncpy(d,row->title.s,row->title.n))&&
        yyjson_mut_obj_add_val(d,v,"url",yyjson_mut_strncpy(d,url,(size_t)n))&&
        yyjson_mut_obj_add_val(d,v,"snippet",yyjson_mut_strncpy(d,row->snippet,row->snippet_size))&&
        yyjson_mut_arr_append(arr,v);
}
bool vr_wiki_response_fixture(yyjson_val *payload,yyjson_mut_doc **output,vr_error *error){
    if(!output)return false;
    *output=NULL;vr_error_clear(error);
    yyjson_mut_doc *d=NULL;bool ok=false;const char *err=NULL;
    evidence rows[ROWS]={0};size_t count=0U,budget=0U;
    yyjson_val *e,*query,*pages,*complete;
    if(!field(payload,"error",&e))goto done;
    if(e){err="Wikipedia API returned an error";goto receipt;}
    if(!field(payload,"query",&query)||!field(query,"pages",&pages)||!field(payload,"batchcomplete",&complete))goto done;
    if(!yyjson_is_arr(pages)){
        if(!query&&yyjson_is_true(complete))goto receipt;
        err="invalid Wikipedia page response";goto receipt;
    }
    size_t n=yyjson_arr_size(pages);if(n>ROWS)n=ROWS;
    for(size_t i=0;i<n;++i){
        yyjson_val *page=yyjson_arr_get(pages,i),*missing,*invalid,*ns,*id,*t,*x,*rank;
        if(!field(page,"missing",&missing)||!field(page,"invalid",&invalid)||!field(page,"ns",&ns))goto done;
        uint64_t namespace_id,page_id;
        if(missing||invalid||!get_uint(ns,&namespace_id)||namespace_id!=0U)continue;
        if(!field(page,"pageid",&id))goto done;
        if(!get_uint(id,&page_id)||!page_id)continue;
        if(!field(page,"title",&t)||!field(page,"extract",&x)||!field(page,"index",&rank))goto done;
        span heading=text(t),body=text(x);
        if(!qualified(heading,&budget)||!qualified(body,&budget)||!title(&heading))goto done;
        char *summary=NULL;size_t summary_size=0U;
        if(!snippet(body,&summary,&summary_size))goto done;
        if(!heading.n||!summary_size){free(summary);continue;}
        uint64_t order;
        if(!get_uint(rank,&order))order=UINT64_MAX;
        rows[count++]=(evidence){order,page_id,heading,summary,summary_size};
    }
    for(size_t i=1;i<count;++i){
        evidence row=rows[i];size_t j=i;
        while(j&&after(&rows[j-1U],&row)){rows[j]=rows[j-1U];--j;}
        rows[j]=row;
    }
receipt:
    d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=d?(err?yyjson_mut_obj(d):yyjson_mut_arr(d)):NULL;
    if(!root)goto done;
    yyjson_mut_doc_set_root(d,root);
    if(err){
        if(!yyjson_mut_obj_add_str(d,root,"error",err))goto done;
    }else{
        uint64_t seen[3];size_t used=0U;
        for(size_t i=0;i<count&&used<3U;++i){
            bool duplicate=false;
            for(size_t j=0;j<used;++j)if(seen[j]==rows[i].id){duplicate=true;break;}
            if(duplicate)continue;
            if(!append(d,root,&rows[i]))goto done;
            seen[used++]=rows[i].id;
        }
    }
    *output=d;d=NULL;ok=true;
done:
    for(size_t i=0;i<count;++i)free(rows[i].snippet);
    if(d)yyjson_mut_doc_free(d);
    if(!ok)vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"synthetic wiki response outside qualified bounds");
    return ok;
}
