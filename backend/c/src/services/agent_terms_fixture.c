#include "videoroll/agent_terms_fixture.h"
#include "videoroll/translation_glossary.h"
#include "videoroll/management.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>

#define INPUT_BYTES (1024U*1024U)
#define ROWS 60U
#define ACCEPTED 25U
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
static bool append(yyjson_mut_doc *d,yyjson_mut_val *a,span source,span target,span note){
    yyjson_mut_val *row=yyjson_mut_obj(d);
    return row&&yyjson_mut_obj_add_val(d,row,"source",yyjson_mut_strncpy(d,source.s,source.n))&&
        yyjson_mut_obj_add_val(d,row,"target",yyjson_mut_strncpy(d,target.s,target.n))&&
        yyjson_mut_obj_add_val(d,row,"note",yyjson_mut_strncpy(d,note.s,note.n))&&yyjson_mut_arr_append(a,row);
}
bool vr_agent_terms_fixture(const char *source,size_t source_length,yyjson_val *result,
    yyjson_val *glossary,yyjson_mut_doc **output,vr_error *error){
    if(!output)return false;
    *output=NULL;vr_error_clear(error);
    size_t budget=0U,count=0U;bool ok=false;
    yyjson_mut_doc *d=NULL;owned_span seen[ACCEPTED]={0};span olds[ACCEPTED],targets[ACCEPTED],notes[ACCEPTED];
    yyjson_val *terms=NULL;
    if(!qualified((span){source,source_length},&budget,NULL,0U,NULL)||!field(result,"terms",&terms))goto done;
    size_t rows=yyjson_is_arr(terms)?yyjson_arr_size(terms):0U;
    if(rows>ROWS)rows=ROWS;
    for(size_t i=0;i<rows&&count<ACCEPTED;++i){
        yyjson_val *row=yyjson_arr_get(terms,i),*o,*t,*n;
        if(!field(row,"source",&o)||!field(row,"target",&t))goto done;
        span old=text(o),target=text(t);size_t old_count,target_count,tmp=0U;
        if(!qualified(old,&budget,NULL,0U,NULL)||!qualified(target,&budget,NULL,0U,NULL)||
           !trim(&old)||!trim(&target)||!qualified(old,&tmp,&old_count,0U,NULL)||
           !qualified(target,&tmp,&target_count,0U,NULL))goto done;
        if(!old_count||!target_count||old_count>100U||target_count>160U)continue;
        bool mentions=false;
        if(!vr_translation_mentions(source,source_length,old.s,old.n,&mentions,error))goto done;
        if(!mentions)continue;
        owned_span key;
        if(!lower(old,&key))goto done;
        bool duplicate=false;
        for(size_t j=0;j<count;++j)if(seen[j].n==key.n&&!memcmp(seen[j].s,key.s,key.n)){duplicate=true;break;}
        if(duplicate){free(key.s);continue;}
        if(!field(row,"note",&n)){free(key.s);goto done;}
        span note=text(n);size_t cut;
        if(!qualified(note,&budget,NULL,180U,&cut)){free(key.s);goto done;}
        note.n=cut;seen[count]=key;olds[count]=old;targets[count]=target;notes[count]=note;++count;
    }
    d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL,*accepted=d?yyjson_mut_arr(d):NULL,*survivors=d?yyjson_mut_arr(d):NULL;
    if(!root||!accepted||!survivors||!yyjson_mut_obj_add_val(d,root,"accepted",accepted)||
       !yyjson_mut_obj_add_val(d,root,"survivors",survivors))goto done;
    yyjson_mut_doc_set_root(d,root);
    /* Original first fills 25 accepted entries, then retain removes explicit
     * glossary conflicts. Never refill from entries beyond the accepted cap. */
    for(size_t i=0;i<count;++i){
        bool conflict=false;
        if(!append(d,accepted,olds[i],targets[i],notes[i])||
           !vr_translation_glossary_contains(glossary,olds[i].s,olds[i].n,&conflict,error)||
           (!conflict&&!append(d,survivors,olds[i],targets[i],notes[i])))goto done;
    }
    *output=d;d=NULL;ok=true;
done:
    for(size_t i=0;i<count;++i)free(seen[i].s);
    if(d)yyjson_mut_doc_free(d);
    if(!ok)vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"synthetic agent term input outside qualified bounds");
    return ok;
}
