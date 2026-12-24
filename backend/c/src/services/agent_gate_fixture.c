#include "videoroll/agent_gate_fixture.h"
#include "videoroll/translation_glossary.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>
#define INPUT_BYTES (1024U*1024U)
#define ROWS 80U
#define KNOWN_LIMIT 256U
typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n;} owned_span;

/* Input is an already projected Value. Resolve repeated keys last-wins
 * in the fixture adapter, bounded before walking an object. */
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
static bool qualified(span s,size_t *budget,size_t *chars,size_t limit,size_t *prefix){
    if(!s.s||s.n>INPUT_BYTES-*budget)return false;
    size_t count=0U,cut=0U;
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if(cp<0||u_charType(cp)==U_UNASSIGNED)return false;
        if(++count<=limit)cut=(size_t)i;
    }
    *budget+=s.n;
    if(chars)*chars=count;
    if(prefix)*prefix=cut;
    return true;
}
static bool trim(span *s){
    size_t start,n;
    if(!vr_management_trim_unicode_space(s->s,s->n,&start,&n))return false;
    s->s+=start;s->n=n;return true;
}
static bool lower(span s,owned_span *out){
    *out=(owned_span){0};UErrorCode status=U_ZERO_ERROR;
    UCaseMap *map=ucasemap_open("",0,&status);
    if(!map||U_FAILURE(status)){if(map)ucasemap_close(map);return false;}
    int32_t n=ucasemap_utf8ToLower(map,NULL,0,s.s,(int32_t)s.n,&status);
    if(n<0||n>1200||(U_FAILURE(status)&&status!=U_BUFFER_OVERFLOW_ERROR)){
        ucasemap_close(map);return false;
    }
    char *p=malloc((size_t)n+1U);
    if(!p){ucasemap_close(map);return false;}
    status=U_ZERO_ERROR;int32_t got=ucasemap_utf8ToLower(map,p,n+1,s.s,(int32_t)s.n,&status);
    ucasemap_close(map);
    if(U_FAILURE(status)||got!=n){free(p);return false;}
    *out=(owned_span){p,(size_t)n};return true;
}

typedef struct {span term,category,scope;owned_span key;double priority;bool need_search;} candidate;
static bool equal(span s,const char *v){size_t n=strlen(v);return s.n==n&&!memcmp(s.s,v,n);}
static bool member(span s,const char *const *list,size_t n){
    for(size_t i=0;i<n;++i)if(equal(s,list[i]))return true;
    return false;
}
static unsigned char ascii_lower(unsigned char c){return c>='A'&&c<='Z'?(unsigned char)(c+32U):c;}
static bool ascii_equal(span a,span b){
    if(a.n!=b.n)return false;
    for(size_t i=0;i<a.n;++i)if(ascii_lower((unsigned char)a.s[i])!=ascii_lower((unsigned char)b.s[i]))return false;
    return true;
}
static bool greater(double a,double b){
    return a>b||(a==0.0&&b==0.0&&!signbit(a)&&signbit(b));
}
static bool add(yyjson_mut_doc *d,yyjson_mut_val *arr,const candidate *c){
    yyjson_mut_val *row=yyjson_mut_obj(d);
    return row&&yyjson_mut_obj_add_val(d,row,"term",yyjson_mut_strncpy(d,c->term.s,c->term.n))&&
        yyjson_mut_obj_add_val(d,row,"category",yyjson_mut_strncpy(d,c->category.s,c->category.n))&&
        yyjson_mut_obj_add_val(d,row,"scope",yyjson_mut_strncpy(d,c->scope.s,c->scope.n))&&
        yyjson_mut_obj_add_real(d,row,"priority",c->priority)&&
        yyjson_mut_obj_add_bool(d,row,"need_search",c->need_search)&&yyjson_mut_arr_append(arr,row);
}
vr_agent_gate_status vr_agent_gate_fixture(vr_agent_gate_text source,yyjson_val *result,
    const vr_agent_gate_known *known,size_t known_count,yyjson_mut_doc **output,vr_error *error){
    if(!output)return VR_AGENT_GATE_HELD;
    *output=NULL;vr_error_clear(error);
    vr_agent_gate_status status=VR_AGENT_GATE_HELD;yyjson_mut_doc *doc=NULL;
    size_t count=0U,budget=0U;
    candidate rows[ROWS]={0};span local[KNOWN_LIMIT];size_t local_count=0U;
    yyjson_val *terms=NULL;
    if(!field(result,"terms",&terms))goto done;
    if(!yyjson_is_arr(terms)){status=VR_AGENT_GATE_MISSING_TERMS;goto done;}
    if(known_count>KNOWN_LIMIT||(known_count&&!known)||
       !qualified((span){source.data,source.length},&budget,NULL,0U,NULL))goto done;
    for(size_t i=0;i<known_count;++i){
        span kind={known[i].kind.data,known[i].kind.length},title={known[i].title.data,known[i].title.length};
        if(!isfinite(known[i].score)||!qualified(kind,&budget,NULL,0U,NULL)||
           !qualified(title,&budget,NULL,0U,NULL))goto done;
        if(equal(kind,"term")&&known[i].score>=0.99){
            if(!trim(&title))goto done;
            local[local_count++]=title;
        }
    }
    static const char *const categories[]={"proper_noun","acronym","domain_jargon",
        "work_specific_term","ambiguous_term","community_meme","technical_standard","task_context"};
    static const char *const scopes[]={"global","series","task"};
    size_t n=yyjson_arr_size(terms);if(n>ROWS)n=ROWS;
    for(size_t i=0;i<n;++i){
        yyjson_val *row=yyjson_arr_get(terms,i),*t,*c,*s,*rag;
        if(!field(row,"term",&t)||!field(row,"category",&c)||!field(row,"scope",&s)||!field(row,"need_rag",&rag))goto done;
        span term=text(t),category=text(c),scope=text(s);size_t chars=0U,temporary=0U;
        if(!member(category,categories,sizeof(categories)/sizeof(categories[0]))||
           !member(scope,scopes,sizeof(scopes)/sizeof(scopes[0]))||!yyjson_is_true(rag))continue;
        if(!qualified(term,&budget,NULL,0U,NULL)||!trim(&term)||
           !qualified(term,&temporary,&chars,0U,NULL))goto done;
        if(chars<2U||chars>100U)continue;
        bool mentions=false;
        if(!vr_translation_mentions(source.data,source.length,term.s,term.n,&mentions,error))goto done;
        if(!mentions)continue;
        owned_span key;
        if(!lower(term,&key))goto done;
        bool duplicate=false;
        for(size_t j=0;j<count;++j)if(rows[j].key.n==key.n&&!memcmp(rows[j].key.s,key.s,key.n)){duplicate=true;break;}
        if(duplicate){free(key.s);continue;}
        bool match=false;
        for(size_t j=0;j<local_count&&!match;++j)match=ascii_equal(local[j],term);
        yyjson_val *priority,*search;
        if(!field(row,"priority",&priority)||!field(row,"need_search",&search)){free(key.s);goto done;}
        double p=yyjson_is_num(priority)?yyjson_get_num(priority):0.0;
        if(!isfinite(p)){free(key.s);goto done;}
        if(p<0.0)p=0.0;else if(p>1.0)p=1.0;
        rows[count++]=(candidate){term,category,scope,key,p,yyjson_is_true(search)&&!match};
    }
    /* Rust stable descending total_cmp: +0 precedes -0, all other finite
     * clamped values compare ordinarily. Insertion sort preserves ties. */
    for(size_t i=1;i<count;++i){
        candidate row=rows[i];size_t j=i;
        while(j&&greater(row.priority,rows[j-1U].priority)){rows[j]=rows[j-1U];--j;}
        rows[j]=row;
    }
    doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=doc?yyjson_mut_arr(doc):NULL;
    if(!arr)goto done;
    yyjson_mut_doc_set_root(doc,arr);
    for(size_t i=0;i<count&&i<12U;++i)if(!add(doc,arr,&rows[i]))goto done;
    *output=doc;doc=NULL;status=VR_AGENT_GATE_OK;
done:
    for(size_t i=0;i<count;++i)free(rows[i].key.s);
    if(doc)yyjson_mut_doc_free(doc);
    if(status==VR_AGENT_GATE_MISSING_TERMS)vr_error_set(error,VR_ERROR_UNAVAILABLE,"research gate response missing terms");
    else if(status==VR_AGENT_GATE_HELD)vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"synthetic research gate outside qualified bounds");
    return status;
}
