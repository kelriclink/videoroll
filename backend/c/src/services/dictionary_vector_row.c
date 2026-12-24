#define _POSIX_C_SOURCE 200809L
#include "videoroll/dictionary_vector_row.h"
#include "videoroll/subtitle_knowledge_term.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#define FIELD_CAP 65536U
#define ITEM_CAP (1024U*1024U)
#define NODE_CAP 8192U
static vr_dictionary_vector_row_result stop(unsigned s,const char *d){return(vr_dictionary_vector_row_result){.status=s,.detail=d};}
static vr_embedding_text_span lit(const char *s){return(vr_embedding_text_span){s,strlen(s)};}
static vr_embedding_text_span text(const yyjson_val *v){return(vr_embedding_text_span){yyjson_get_str(v),yyjson_is_str(v)?yyjson_get_len(v):0U};}
static vr_embedding_text_span get(const yyjson_val *v,const char *k){return text(yyjson_obj_get(v,k));}
static bool equal(vr_embedding_text_span s,const char *x){size_t n=strlen(x);return s.data&&s.length==n&&!memcmp(s.data,x,n);}
static bool bounded(vr_embedding_text_span s){return s.length<=FIELD_CAP&&(s.data||!s.length)&&(!s.data||!memchr(s.data,0,s.length));}
static char *trim(vr_embedding_text_span s,const char *fallback){if(!s.data)s=lit(fallback);return bounded(s)?vr_knowledge_term_trim(s.data,s.length):NULL;}
static bool canonical(vr_embedding_text_span s){if(!s.data||s.length!=36U)return false;
    for(size_t i=0;i<s.length;i++){unsigned char c=(unsigned char)s.data[i];
        if(i==8U||i==13U||i==18U||i==23U){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}
    return true;
}
static bool budget(const yyjson_val *v,size_t depth,size_t *nodes,size_t *bytes){
    if(!v||++*nodes>NODE_CAP||depth>64U)return false;
    if(yyjson_is_str(v)){size_t n=yyjson_get_len(v);if(n>ITEM_CAP-*bytes)return false;*bytes+=n;return true;}
    if(yyjson_is_num(v))return !yyjson_is_real(v)||isfinite(yyjson_get_real(v));
    if(yyjson_is_null(v)||yyjson_is_bool(v))return true;
    if(yyjson_is_arr(v)){yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val *x;
        while((x=yyjson_arr_iter_next(&it)))if(!budget(x,depth+1U,nodes,bytes))return false;
        return true;}
    if(yyjson_is_obj(v)){yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val *k;
        while((k=yyjson_obj_iter_next(&it)))if(!budget(k,depth+1U,nodes,bytes)||!budget(yyjson_obj_iter_get_val(k),depth+1U,nodes,bytes))return false;
        return true;}
    return false;
}
static bool add_span(yyjson_mut_doc *d,yyjson_mut_val *o,const char *k,vr_embedding_text_span s){return s.data&&bounded(s)&&yyjson_mut_obj_add_strncpy(d,o,k,s.data,s.length);}
vr_dictionary_vector_row_result vr_dictionary_vector_row(const vr_dictionary_vector_row_input *in){
    if(!in||!in->typed||!canonical(in->entry_id)||!bounded(in->gate))return stop(0U,"fixture hold");
    if(!equal(in->gate,"true")&&!equal(in->gate,"1"))return stop(409U,"conflict: V1 dictionary writes disabled");
    double confidence=in->confidence_present?in->confidence:0.85;
    if(!isfinite(confidence)||confidence<0.0||confidence>1.0)return stop(400U,"invalid input: confidence must be between 0 and 1");
    if(!in->entry_found)return stop(404U,"resource not found: dictionary entry not found");
    size_t nodes=0,bytes=0;const yyjson_val *item=in->item;
    if(!yyjson_is_obj(item)||!budget(item,0U,&nodes,&bytes))return stop(0U,"fixture hold");
    vr_dictionary_vector_row_result out=stop(0U,"fixture hold");
    char *translation=NULL,*term=NULL,*normalized=NULL,*target=NULL,*domain=NULL,*description=NULL,*status=NULL;
    char *alias_wire=NULL,*alias_json=NULL;yyjson_doc *alias_doc=NULL;vr_embedding_text_span *aliases=NULL;
    vr_knowledge_vector_bind_result bind={0};yyjson_mut_doc *doc=NULL;
    const yyjson_val *trans=yyjson_obj_get(item,"translations");
    if(yyjson_is_arr(trans)){yyjson_arr_iter it=yyjson_arr_iter_with(trans);yyjson_val *v;
        while((v=yyjson_arr_iter_next(&it))){if(!yyjson_is_str(v))continue;
            translation=trim(text(v),"");if(!translation)goto done;
            if(*translation)break;
            free(translation);translation=NULL;}}
    if(!translation){out=stop(400U,"invalid input: dictionary entry has no translation");goto done;}
    if(!in->load_qualified)goto done;
    term=trim(get(item,"term"),"");if(!term||!*term)goto done; /* narrower B47 qualified term */
    normalized=vr_knowledge_term_normalize(term);target=trim(get(item,"target_lang"),"zh");
    domain=trim(get(item,"domain"),"");description=trim(get(item,"definition"),"");
    if(!normalized||!target||!domain||!description)goto done;
    if(!*target){free(target);target=strdup("zh");}
    if(!*domain){free(domain);domain=trim(in->rag_domain,"");}
    if(!*description){free(description);description=trim(get(item,"pos"),"");}
    if(!target||!domain||!description)goto done;
    const yyjson_val *raw_aliases=yyjson_obj_get(item,"aliases");
    alias_wire=raw_aliases?yyjson_val_write(raw_aliases,0,NULL):strdup("null");if(!alias_wire)goto done;
    vr_error error;alias_json=vr_knowledge_term_aliases_json(alias_wire,&error);if(!alias_json)goto done;
    alias_doc=yyjson_read(alias_json,strlen(alias_json),0);if(!alias_doc)goto done;
    yyjson_val *arr=yyjson_doc_get_root(alias_doc);if(!yyjson_is_arr(arr))goto done;
    size_t count=yyjson_arr_size(arr);
    if(count>VR_EMBEDDING_TEXT_MAX_ALIASES)goto done;
    aliases=calloc(count?count:1U,sizeof(*aliases));if(!aliases)goto done;
    for(size_t i=0;i<count;i++)aliases[i]=text(yyjson_arr_get(arr,i));
    vr_knowledge_vector_input bi={.validated=true,.load_qualified=true,
        .fields={.kind=lit("term"),.term=lit(term),.translation=lit(translation),.domain=lit(domain),.title=lit(""),.content=lit(""),.description=lit(description)},
        .aliases=aliases,.alias_count=count,.provider=in->provider,.model=in->model,.expected_dimensions=in->expected_dimensions,.outcome=in->outcome,.vector=in->vector};
    bind=vr_knowledge_vector_bind(&bi);if(!bind.ready){out=stop(bind.status,bind.detail);goto done;}
    /* Source provenance uses exact nonempty first candidate, not trimmed. */
    vr_embedding_text_span source=get(item,"source_name"),url=get(item,"source_url");
    if(!source.length)source=get(item,"source_slug");
    if(!source.data)source=lit("dictionary");
    if(!url.length)url=get(item,"license_url");
    if(!url.data)url=lit("");
    vr_embedding_text_span license=get(item,"license"),attribution=get(item,"attribution");
    if(!license.data)license=lit("");
    if(!attribution.data)attribution=lit("");
    const yyjson_val *quality=yyjson_obj_get(item,"quality");double q=yyjson_is_num(quality)?yyjson_get_num(quality):0.0;
    if(!isfinite(q))goto done;
    /* Qualified finite values: original Rust max takes the second operand
     * on equal signed-zero values, then clamp preserves an in-range -0.0. */
    confidence=q>confidence?q:confidence;
    if(confidence<0.0)confidence=0.0;
    else if(confidence>1.0)confidence=1.0;
    status=trim(in->status,"approved");if(!status)goto done;
    if(!*status){free(status);status=strdup("approved");}if(!status)goto done;
    doc=yyjson_mut_doc_new(NULL);if(!doc)goto done;
    yyjson_mut_val *root=yyjson_mut_obj(doc),*sources=yyjson_mut_arr(doc),*src=yyjson_mut_obj(doc);
    if(!root||!sources||!src)goto done;
    bool ok=add_span(doc,src,"source",source)&&add_span(doc,src,"url",url)&&add_span(doc,src,"license",license)&&
        add_span(doc,src,"attribution",attribution)&&add_span(doc,src,"dictionary_entry_id",in->entry_id)&&yyjson_mut_arr_append(sources,src)&&
        yyjson_mut_obj_add_str(doc,root,"item_type","term")&&yyjson_mut_obj_add_strcpy(doc,root,"term",term)&&
        yyjson_mut_obj_add_strcpy(doc,root,"normalized_term",normalized)&&yyjson_mut_obj_add_strcpy(doc,root,"translation",translation)&&
        yyjson_mut_obj_add_strcpy(doc,root,"target_lang",target)&&yyjson_mut_obj_add_strcpy(doc,root,"domain",domain)&&
        yyjson_mut_obj_add_val(doc,root,"aliases",yyjson_val_mut_copy(doc,arr))&&yyjson_mut_obj_add_str(doc,root,"title","")&&
        yyjson_mut_obj_add_str(doc,root,"content","")&&yyjson_mut_obj_add_strcpy(doc,root,"description",description)&&
        yyjson_mut_obj_add_val(doc,root,"sources",sources)&&yyjson_mut_obj_add_real(doc,root,"confidence",confidence)&&
        yyjson_mut_obj_add_strcpy(doc,root,"status",status)&&yyjson_mut_obj_add_str(doc,root,"created_by","dictionary_import")&&
        (bind.literal?yyjson_mut_obj_add_strcpy(doc,root,"embedding_literal",bind.literal):yyjson_mut_obj_add_null(doc,root,"embedding_literal"))&&
        yyjson_mut_obj_add_strcpy(doc,root,"embedding_model",bind.model)&&yyjson_mut_obj_add_strcpy(doc,root,"embedding_text_hash",bind.hash);
    if(ok){yyjson_mut_doc_set_root(doc,root);out.row=yyjson_mut_write(doc,0,NULL);if(out.row){out.ready=true;out.status=0U;out.detail=NULL;}}
done:
    yyjson_mut_doc_free(doc);free(translation);free(term);free(normalized);free(target);free(domain);free(description);free(status);
    free(alias_wire);free(alias_json);yyjson_doc_free(alias_doc);free(aliases);vr_knowledge_vector_bind_clear(&bind);return out;
}
