#include "videoroll/specialist_action_fixture.h"
#include "videoroll/translation_glossary.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>
#define INPUT_BYTES (1024U*1024U)
typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n;} owned;
typedef struct {size_t chars,prefix;bool control;} shape;
static bool scan(span s,size_t limit,shape *out){
    *out=(shape){0};
    if(!s.s||s.n>INPUT_BYTES)return false;
    for(int32_t i=0;i<(int32_t)s.n;){
        UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if(cp<0||u_charType(cp)==U_UNASSIGNED)return false;
        if(++out->chars<=limit)out->prefix=(size_t)i;
        if(u_charType(cp)==U_CONTROL_CHAR)out->control=true;
    }
    return true;
}
static bool trim(span *s){
    size_t start,n;
    if(!vr_management_trim_unicode_space(s->s,s->n,&start,&n))return false;
    s->s+=start;s->n=n;return true;
}
static bool eq(span s,const char *literal){size_t n=strlen(literal);return s.n==n&&!memcmp(s.s,literal,n);}
static span text(yyjson_val *v){
    return yyjson_is_str(v)?(span){yyjson_get_str(v),yyjson_get_len(v)}:(span){NULL,0U};
}
/* RetrievalQuery::key after validated raw text: whitespace collapse then
 * whole-string Unicode lowercase (not NFKC/casefold); both are Knowledge. */
static bool key(span s,owned *out){
    *out=(owned){0};char *collapsed=malloc(s.n+1U);
    if(!collapsed)return false;
    size_t used=0U;bool pending=false;
    for(int32_t i=0;i<(int32_t)s.n;){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if(u_isUWhiteSpace(cp)){pending=used!=0U;continue;}
        if(pending){collapsed[used++]=' ';pending=false;}
        size_t width=(size_t)(i-start);memcpy(collapsed+used,s.s+start,width);used+=width;
    }
    UErrorCode status=U_ZERO_ERROR;UCaseMap *map=ucasemap_open("",0,&status);
    if(!map||U_FAILURE(status)){if(map)ucasemap_close(map);free(collapsed);return false;}
    int32_t n=ucasemap_utf8ToLower(map,NULL,0,collapsed,(int32_t)used,&status);
    if(n<0||n>3000||(U_FAILURE(status)&&status!=U_BUFFER_OVERFLOW_ERROR)){
        ucasemap_close(map);free(collapsed);return false;
    }
    char *p=malloc((size_t)n+1U);
    if(!p){ucasemap_close(map);free(collapsed);return false;}
    status=U_ZERO_ERROR;int32_t got=ucasemap_utf8ToLower(map,p,n+1,collapsed,(int32_t)used,&status);
    ucasemap_close(map);free(collapsed);
    if(U_FAILURE(status)||got!=n){free(p);return false;}
    *out=(owned){p,(size_t)n};return true;
}
static bool valid_query(span *s,bool *valid){
    shape a;
    if(!scan(*s,250U,&a)||!trim(s)||!scan(*s,250U,&a))return false;
    *valid=a.chars>0U&&a.chars<=250U&&!a.control;return true;
}
static bool set(yyjson_mut_doc *d,yyjson_mut_val *v,const char *k,span s){
    return yyjson_mut_obj_add_val(d,v,k,yyjson_mut_strncpy(d,s.s,s.n));
}
bool vr_specialist_action_fixture(yyjson_val *value,vr_specialist_text raw_term,bool can_search,
    yyjson_mut_doc **output,vr_error *error){
    if(!output)return false;
    *output=NULL;vr_error_clear(error);
    yyjson_mut_doc *d=NULL;bool ok=false;
    const char *err=NULL;
    span term={raw_term.data,raw_term.length},target={0},note={"",0U},query={0};
    yyjson_val *action=NULL,*t=NULL,*n=NULL,*q=NULL;
    bool other=false,is_search=false,empty=false;
    shape sh;
    /* Legacy serde can accept a sequence; hold that unqualified shape
     * rather than pretending it was the ordinary projected object. */
    if(yyjson_is_arr(value))goto done;
    if(yyjson_is_obj(value)){
        if(yyjson_obj_size(value)>256U)goto done;
        size_t i,max;yyjson_val *k,*v;
        yyjson_obj_foreach(value,i,max,k,v){
            span name=text(k);
            if(eq(name,"action"))action=v;
            else if(eq(name,"target"))t=v;
            else if(eq(name,"note"))n=v;
            else if(eq(name,"query"))q=v;
            else other=true;
        }
    }
    if(action){
        span a=text(action);
        is_search=a.s&&eq(a,"search_knowledge");
        bool finish=a.s&&eq(a,"finish");
        if(other||(!is_search&&!finish)||(is_search&&(!yyjson_is_str(q)||t||n))||
           (finish&&(!yyjson_is_str(t)||q||(n&&!yyjson_is_str(n))))){
            err="unknown or malformed specialist action";goto receipt;
        }
    }else if(other||!yyjson_is_str(t)||q||(n&&!yyjson_is_str(n))){
        err="invalid specialist finish";goto receipt;
    }
    if(is_search){
        if(!can_search){err="specialist lookup limit reached";goto receipt;}
        query=text(q);span original=term;
        bool valid;
        if(!valid_query(&query,&valid))goto done;
        if(!valid){err="research query outside bounded limit";goto receipt;}
        if(!valid_query(&original,&valid))goto done;
        if(!valid){err="research query outside bounded limit";goto receipt;}
        owned a,b;
        if(!key(query,&a))goto done;
        if(!key(original,&b)){free(a.s);goto done;}
        bool duplicate=a.n==b.n&&!memcmp(a.s,b.s,a.n);
        free(a.s);free(b.s);
        if(duplicate){err="duplicate or ungrounded specialist query";goto receipt;}
        bool mentions=false;
        if(!vr_translation_mentions(query.s,query.n,term.s,term.n,&mentions,error))goto done;
        if(!mentions){err="duplicate or ungrounded specialist query";goto receipt;}
    }else{
        target=text(t);
        if(!scan(target,160U,&sh)||!trim(&target)||!scan(target,160U,&sh))goto done;
        if(sh.chars>160U||sh.control){err="invalid specialist translation";goto receipt;}
        empty=sh.chars==0U;
        if(!empty){
            if(n)note=text(n);
            if(!scan(term,0U,&sh)||!scan(note,180U,&sh))goto done;
            note.n=sh.prefix;
        }
    }
receipt:
    d=yyjson_mut_doc_new(NULL);yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL;
    if(!root)goto done;
    yyjson_mut_doc_set_root(d,root);
    if(err){
        if(!yyjson_mut_obj_add_str(d,root,"error",err))goto done;
    }else if(is_search){
        if(!set(d,root,"search",query))goto done;
    }else if(empty){
        if(!yyjson_mut_obj_add_null(d,root,"finish"))goto done;
    }else{
        yyjson_mut_val *row=yyjson_mut_obj(d);
        if(!row||!set(d,row,"source",term)||!set(d,row,"target",target)||!set(d,row,"note",note)||
           !yyjson_mut_obj_add_val(d,root,"finish",row))goto done;
    }
    *output=d;d=NULL;ok=true;
done:
    if(d)yyjson_mut_doc_free(d);
    if(!ok)vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"synthetic specialist action outside qualified bounds");
    return ok;
}
