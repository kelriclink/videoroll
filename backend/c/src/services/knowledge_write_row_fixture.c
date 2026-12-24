#include "videoroll/knowledge_write_row_fixture.h"
#include "videoroll/rag_original_hit_fixture.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/utf8.h>

#define SPAN(s) ((vr_knowledge_write_span){(s),sizeof(s)-1U})

static bool valid(vr_knowledge_write_span s,size_t *bytes){
    if(!s.data||s.length>VR_KNOWLEDGE_WRITE_ROW_BYTES-*bytes||memchr(s.data,0,s.length))return false;
    for(int32_t i=0;i<(int32_t)s.length;){
        UChar32 cp;U8_NEXT((const uint8_t*)s.data,i,(int32_t)s.length,cp);
        if(cp<0)return false;
    }
    *bytes+=s.length;return true;
}
static bool equal(vr_knowledge_write_span a,vr_knowledge_write_span b){
    return a.data&&b.data&&a.length==b.length&&!memcmp(a.data,b.data,a.length);
}
static vr_knowledge_write_span text(const yyjson_val *v){
    return yyjson_is_str(v)?(vr_knowledge_write_span){yyjson_get_str(v),yyjson_get_len(v)}:
        (vr_knowledge_write_span){0};
}
static bool rust_space(UChar32 cp){
    return (cp>=9&&cp<=13)||cp==0x20||cp==0x85||cp==0xa0||cp==0x1680||
           (cp>=0x2000&&cp<=0x200a)||cp==0x2028||cp==0x2029||cp==0x202f||
           cp==0x205f||cp==0x3000;
}
static vr_knowledge_write_span trim(vr_knowledge_write_span s){
    int32_t first=(int32_t)s.length,last=first;bool found=false;
    for(int32_t i=0;i<(int32_t)s.length;){
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t*)s.data,i,(int32_t)s.length,cp);
        if(!rust_space(cp)){if(!found)first=start;found=true;last=i;}
    }
    return(vr_knowledge_write_span){s.data+first,(size_t)(last-first)};
}
static vr_knowledge_write_span fallback(vr_knowledge_write_span s,vr_knowledge_write_span def){
    s=trim(s);return s.length?s:def;
}

/* A deliberately bounded subset of already materialized fictional Value:
 * exact small integers, strings, objects, arrays, null and bool. Hold real
 * numeric lexemes and repeated object keys rather than extrapolate C JSON
 * representation to source serde Value. No external source interpretation. */
static bool source_value(const yyjson_val *v,size_t depth,size_t *nodes,size_t *bytes){
    if(!v||depth>16U||++*nodes>4096U)return false;
    if(yyjson_is_str(v))return valid(text(v),bytes);
    if(yyjson_is_null(v)||yyjson_is_bool(v))return true;
    if(yyjson_is_uint(v))return yyjson_get_uint(v)<=UINT64_C(9007199254740991);
    if(yyjson_is_sint(v))return yyjson_get_sint(v)>=-INT64_C(9007199254740991)&&
        yyjson_get_sint(v)<=INT64_C(9007199254740991);
    size_t i,n;yyjson_val *item,*key;
    if(yyjson_is_arr(v)){
        yyjson_arr_foreach(v,i,n,item)if(!source_value(item,depth+1U,nodes,bytes))return false;
        return true;
    }
    if(yyjson_is_obj(v)){
        if(yyjson_obj_size(v)>256U)return false;
        yyjson_obj_foreach(v,i,n,key,item){
            vr_knowledge_write_span k=text(key);
            if(!valid(k,bytes))return false;
            size_t j,m;yyjson_val *other,*ignored;
            yyjson_obj_foreach(v,j,m,other,ignored){
                if(j>=i)break;
                if(equal(k,text(other)))return false;
            }
            if(!source_value(item,depth+1U,nodes,bytes))return false;
        }
        return true;
    }
    return false;
}
static bool add(yyjson_mut_doc *d,yyjson_mut_val *o,const char *name,vr_knowledge_write_span s){
    return yyjson_mut_obj_add_val(d,o,name,s.data?yyjson_mut_strncpy(d,s.data,s.length):yyjson_mut_null(d));
}
bool vr_knowledge_write_row(const vr_knowledge_write_row_input *in,yyjson_mut_doc **out){
    if(!out)return false;
    *out=NULL;
    if(!in||in->alias_count>VR_KNOWLEDGE_WRITE_ROW_ALIASES||(in->alias_count&&!in->aliases))return false;
    size_t bytes=0U;
    const vr_knowledge_write_span fields[]={in->kind,in->target_lang,in->term,in->translation,
        in->domain,in->title,in->content,in->description,in->status,in->created_by};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);++i)if(!valid(fields[i],&bytes))return false;
    for(size_t i=0;i<in->alias_count;++i)if(!valid(in->aliases[i],&bytes))return false;
    bool term_kind=equal(in->kind,SPAN("term")),doc_kind=equal(in->kind,SPAN("document"));
    if(!term_kind&&!doc_kind)return false;
    vr_knowledge_write_span term=trim(in->term),translation=trim(in->translation);
    vr_knowledge_write_span title=trim(in->title),content=trim(in->content);
    /* Qualify the typed original validation before projecting sources. */
    if((term_kind&&(!term.length||!translation.length))||
       (doc_kind&&!title.length&&!content.length)||
       !isfinite(in->confidence)||in->confidence<0.0||in->confidence>1.0||
       !yyjson_is_arr(in->sources)||yyjson_arr_size(in->sources)>1024U)return false;
    size_t i,n,nodes=0U;yyjson_val *item;
    yyjson_arr_foreach(in->sources,i,n,item){
        if(!yyjson_is_obj(item)||!source_value(item,0U,&nodes,&bytes))return false;
    }
    if((in->literal.data&&!equal(in->literal,SPAN("fixture-vector-marker")))||
       (!in->literal.data&&in->literal.length)||
       (!equal(in->model,SPAN(""))&&!equal(in->model,SPAN("fixture-model-marker")))||
       (!equal(in->hash,SPAN(""))&&!equal(in->hash,SPAN("fixture-hash-marker"))))return false;

    char *normalized=NULL;size_t normalized_len=0U;
    if(!vr_rag_original_normalize((vr_rag_original_span){term.data,term.length},&normalized,&normalized_len))
        return false;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root=d?yyjson_mut_obj(d):NULL,*row=root?yyjson_mut_obj_add_obj(d,root,"row"):NULL;
    yyjson_mut_val *aliases=row?yyjson_mut_obj_add_arr(d,row,"aliases"):NULL;
    bool eligible=term_kind&&normalized_len>0U,update=eligible&&in->virtual_existing;
    bool ok=aliases&&add(d,row,"item_type",in->kind)&&add(d,row,"term",term)&&
        add(d,row,"normalized_term",(vr_knowledge_write_span){normalized,normalized_len})&&
        add(d,row,"translation",translation)&&add(d,row,"target_lang",fallback(in->target_lang,SPAN("zh")))&&
        add(d,row,"domain",trim(in->domain))&&add(d,row,"title",title)&&add(d,row,"content",content)&&
        add(d,row,"description",trim(in->description))&&
        yyjson_mut_obj_add_val(d,row,"sources",yyjson_val_mut_copy(d,in->sources))&&
        yyjson_mut_obj_add_real(d,row,"confidence",in->confidence)&&
        add(d,row,"status",fallback(in->status,SPAN("approved")))&&
        add(d,row,"created_by",fallback(in->created_by,SPAN("manual")))&&
        add(d,row,"embedding",in->literal)&&add(d,row,"embedding_model",in->model)&&add(d,row,"embedding_text_hash",in->hash)&&
        yyjson_mut_obj_add_bool(d,root,"dedupe_eligible",eligible)&&
        yyjson_mut_obj_add_strcpy(d,root,"virtual_mode",update?"update":"insert")&&
        yyjson_mut_obj_add_bool(d,root,"retain_embedding",update&&!in->literal.data)&&
        yyjson_mut_obj_add_bool(d,root,"retain_embedding_model",update&&!in->model.length)&&
        yyjson_mut_obj_add_bool(d,root,"retain_embedding_hash",update&&!in->hash.length);
    for(size_t j=0;ok&&j<in->alias_count;++j){
        vr_knowledge_write_span alias=trim(in->aliases[j]);
        if(alias.length)ok=yyjson_mut_arr_append(aliases,yyjson_mut_strncpy(d,alias.data,alias.length));
    }
    free(normalized);
    if(!ok){yyjson_mut_doc_free(d);return false;}
    yyjson_mut_doc_set_root(d,root);*out=d;return true;
}
