/* Test-only positive dictionary-promote transaction prototype.
 * Exact original OpenAI missing-key fallback on a disposable marker DB.
 * No HTTP listener, inference, secret extraction or production linkage. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/db.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "videoroll/agent_verification.h"
#include "yyjson.h"
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>
#include <math.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern char **environ;
#define TEXT_MAX (1024U*1024U)
#define ALIAS_MAX (2U*1024U*1024U)
static bool hex_exact(const char *s,size_t n){
    if(strlen(s)!=n)return false;
    for(size_t i=0;i<n;++i)if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f')))return false;
    return true;
}
static bool disposable_dsn(const char *s){
    static const char prefix[]="postgresql://postgres:",host[]="@127.0.0.1:",db[]="/postgres";
    if(strncmp(s,prefix,sizeof(prefix)-1))return false;
    s+=sizeof(prefix)-1;
    if(strlen(s)!=32+sizeof(host)-1+5+sizeof(db)-1)return false;
    char pw[33];memcpy(pw,s,32);pw[32]=0;
    if(!hex_exact(pw,32))return false;
    s+=32;if(strncmp(s,host,sizeof(host)-1))return false;
    s+=sizeof(host)-1;unsigned int port=0;
    for(size_t i=0;i<5;++i){if(s[i]<'0'||s[i]>'9')return false;port=port*10+(unsigned)(s[i]-'0');}
    if(port<32768||port>65535||strcmp(s+5,db))return false;
    for(char **p=environ;*p;++p)if((*p)[0]=='P'&&(*p)[1]=='G')return false;
    return true;
}
static bool uuid(const char *s,char id[37]){
    unsigned char bytes[16];if(!vr_agent_uuid_parse(s,strlen(s),bytes))return false;
    static const char hex[]="0123456789abcdef";size_t at=0;
    for(size_t i=0;i<16;++i){if(i==4||i==6||i==8||i==10)id[at++]='-';id[at++]=hex[bytes[i]>>4];id[at++]=hex[bytes[i]&15];}
    id[at]=0;return true;
}
static char *trim_copy(const char *s,size_t n){
    size_t start=0,len=0;
    if(n>TEXT_MAX||!vr_management_trim_unicode_space(s,n,&start,&len)||memchr(s,0,n))return NULL;
    return strndup(s+start,len);
}
static char *trim_text(const char *s){return s?trim_copy(s,strlen(s)):NULL;}
static char *normalize(const char *term){
    size_t n=strlen(term);if(n>TEXT_MAX)return NULL;
    UErrorCode err=U_ZERO_ERROR;UCaseMap *map=ucasemap_open("",0,&err);char *low=NULL,*out=NULL;
    if(!map||U_FAILURE(err))goto done;
    int32_t required=ucasemap_utf8ToLower(map,NULL,0,term,(int32_t)n,&err);
    if(required<0||required>(int32_t)(3U*TEXT_MAX)||(err!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(err)))goto done;
    low=malloc((size_t)required+1);if(!low)goto done;
    err=U_ZERO_ERROR;int32_t got=ucasemap_utf8ToLower(map,low,required+1,term,(int32_t)n,&err);
    if(U_FAILURE(err)||got!=required)goto done;
    out=malloc((size_t)got+1);if(!out)goto done;
    int32_t at=0;size_t used=0;bool space=false;
    while(at<got){int32_t start=at;UChar32 cp;U8_NEXT((const uint8_t*)low,at,got,cp);
        if(cp<0){free(out);out=NULL;goto done;}
        if(u_isUWhiteSpace(cp)||cp=='-'||cp=='_'){space=used!=0;continue;}
        if(space)out[used++]=' ';
        space=false;size_t width=(size_t)(at-start);memcpy(out+used,low+start,width);used+=width;
    }
    out[used]=0;
done:
    if(map)ucasemap_close(map);
    free(low);return out;
}
typedef struct {yyjson_mut_doc *doc;yyjson_mut_val *arr;bool failed;size_t charged;} alias_state;
static bool alias_visit(const vr_json_document *doc,vr_json_value value,size_t i,void *ctx){
    (void)i;alias_state *s=ctx;const char *text;size_t n;
    if(!vr_json_value_is_string(doc,value,&text,&n))return true;
    char *trimmed=trim_copy(text,n);
    if(!trimmed){s->failed=true;return false;}
    size_t len=strlen(trimmed);
    if(len){
        if(len+64U>ALIAS_MAX-s->charged){s->failed=true;free(trimmed);return false;}
        s->charged+=len+64U;
        yyjson_mut_val *v=yyjson_mut_strncpy(s->doc,trimmed,len);
        if(!v||!yyjson_mut_arr_append(s->arr,v))s->failed=true;
    }
    free(trimmed);return !s->failed;
}
static char *aliases_json(const char *raw,vr_error *error){
    vr_json_document *doc=NULL;
    if(!raw||!vr_json_parse(raw,strlen(raw),ALIAS_MAX,&doc,error))return NULL;
    alias_state a={.doc=yyjson_mut_doc_new(NULL)};
    a.arr=a.doc?yyjson_mut_arr(a.doc):NULL;
    char *result=NULL;
    if(!a.arr)goto done;
    yyjson_mut_doc_set_root(a.doc,a.arr);
    vr_json_value root=vr_json_root_value(doc);
    if(vr_json_value_is_array(doc,root)&&!vr_json_array_visit(doc,root,alias_visit,&a))goto done;
    if(!a.failed)result=yyjson_mut_write(a.doc,0,NULL);
done:
    yyjson_mut_doc_free(a.doc);vr_json_document_free(doc);return result;
}
static char *sources_json(const char *name,const char *slug,const char *url,const char *license_url,
                          const char *license,const char *attribution,const char *id){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);yyjson_mut_val *arr=doc?yyjson_mut_arr(doc):NULL;
    yyjson_mut_val *obj=doc?yyjson_mut_obj(doc):NULL;char *result=NULL;
    if(arr&&obj&&yyjson_mut_obj_add_strcpy(doc,obj,"source",*name?name:slug)&&
       yyjson_mut_obj_add_strcpy(doc,obj,"url",*url?url:license_url)&&
       yyjson_mut_obj_add_strcpy(doc,obj,"license",license)&&yyjson_mut_obj_add_strcpy(doc,obj,"attribution",attribution)&&
       yyjson_mut_obj_add_strcpy(doc,obj,"dictionary_entry_id",id)&&yyjson_mut_arr_append(arr,obj)){
       yyjson_mut_doc_set_root(doc,arr);result=yyjson_mut_write(doc,0,NULL);
    }
    yyjson_mut_doc_free(doc);return result;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool okay=vr_db_transaction_query(tx,sql,0,NULL,&r,e);
    vr_db_result_free(r);return okay;
}
static int promote(vr_db_pool *db,const char *id,const char *status_input,double confidence,vr_error *error){
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1")))return 409;
    if(!isfinite(confidence)||confidence<0.||confidence>1.)return 400;
    /* Explicit synthetic no-key fixture only. The query returns rag_domain
     * and does not retrieve even the dummy cipher. Other configs refuse. */
    vr_db_result *config=NULL,*entry=NULL,*r=NULL;vr_db_transaction *tx=NULL;
    char *term=NULL,*norm=NULL,*target=NULL,*domain=NULL,*description=NULL,*aliases=NULL,*sources=NULL,*status=NULL,*translation=NULL;
    char *v[14]={0};
    char item[37],conf[64];int code=500;const char *stage="entry";
    vr_error_clear(error);
    static const char select[]=
        "SELECT e.term,e.target_lang,e.domain,e.definition,e.pos,e.aliases::text,e.quality::text,"
        "s.name,s.slug,s.source_url,s.license_url,s.license,s.attribution,"
        "COALESCE((SELECT btrim(v#>>'{}',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000') "
        "FROM jsonb_array_elements(CASE WHEN jsonb_typeof(e.translations)='array' THEN e.translations ELSE '[]'::jsonb END)"
        " WITH ORDINALITY AS x(v,ord) WHERE jsonb_typeof(v)='string' AND"
        " btrim(v#>>'{}',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')<>'' ORDER BY ord LIMIT 1),'')"
        " FROM translation_dictionary_entries e JOIN translation_dictionary_sources s ON s.id=e.source_id WHERE e.id=$1::uuid";
    if(!vr_db_query_params(db,select,1,(const char *const[]){id},&entry,error))goto done;
    if(vr_db_result_rows(entry)!=1){code=404;goto done;}
    for(size_t i=0;i<14;++i){
        const char *cell=vr_db_result_value(entry,0,i,NULL);
        if(!cell||strlen(cell)>ALIAS_MAX||!(v[i]=strdup(cell)))goto done;
    }
    /* Result owns the single pool connection; release before config read. */
    vr_db_result_free(entry);entry=NULL;
    if(!*v[13]){code=400;goto done;}
    stage="config";
    if(!vr_db_query_params(db,
       "SELECT CASE WHEN jsonb_typeof(value_json->'rag_domain')='string' THEN value_json->>'rag_domain' ELSE '' END "
       "FROM app_settings WHERE key='subtitle.translate' AND value_json->>'rag_embedding_provider'='openai' "
       "AND value_json->'rag_embedding_openai'->>'api_key_enc'='' "
       "AND value_json->'rag_embedding_openai'->>'base_url'='http://127.0.0.1:1/v1'",0,NULL,&config,error))goto done;
    if(vr_db_result_rows(config)!=1){code=501;goto done;}
    stage="term";translation=trim_text(v[13]);term=trim_text(v[0]);if(!term||!translation)goto done;
    stage="defaults";norm=normalize(term);target=trim_text(v[1]);domain=trim_text(v[2]);description=trim_text(v[3]);
    if(!norm||!target||!domain||!description)goto done;
    if(!*target){free(target);target=strdup("zh");}
    if(!*domain){free(domain);domain=trim_text(vr_db_result_value(config,0,0,NULL));}
    if(!*description){free(description);description=trim_text(v[4]);}
    stage="metadata";aliases=aliases_json(v[5],error);sources=sources_json(v[7],v[8],v[9],v[10],v[11],v[12],id);
    status=trim_text(status_input);
    if(status&&!*status){free(status);status=strdup("approved");}
    if(!target||!domain||!description||!aliases||!sources||!status)goto done;
    char *end=NULL;double quality=strtod(v[6],&end);
    if(!end||*end||!isfinite(quality))quality=0.;
    double final=fmin(1.,fmax(0.,fmax(quality,confidence)));
    snprintf(conf,sizeof(conf),"%.17g",final);
    vr_db_result_free(entry);entry=NULL;vr_db_result_free(config);config=NULL;
    stage="transaction";if(!vr_db_transaction_begin(db,&tx,error)||!command(tx,"SET LOCAL statement_timeout='3000ms'",error))goto done;
    if(!vr_db_transaction_query(tx,"SELECT id::text FROM translation_knowledge_items WHERE item_type='term' "
       "AND target_lang=$1 AND domain=$2 AND normalized_term=$3 LIMIT 1 FOR UPDATE",
       3,(const char *const[]){target,domain,norm},&r,error))goto done;
    bool existing=vr_db_result_rows(r)>0;
    if(existing){const char *old=vr_db_result_value(r,0,0,NULL);if(!old||strlen(old)!=36)goto done;memcpy(item,old,37);}
    vr_db_result_free(r);r=NULL;
    stage="write";
    if(existing){
        if(!vr_db_transaction_query(tx,
          "UPDATE translation_knowledge_items SET term=$2,translation=$3,aliases=$4::jsonb,title='',content='',"
          "description=$5,sources=$6::jsonb,confidence=$7,status=$8,created_by='dictionary_import',"
          "embedding=COALESCE($9::vector,embedding),embedding_model=CASE WHEN $10::text<>'' THEN $10 ELSE embedding_model END,"
          "embedding_text_hash=CASE WHEN $11::text<>'' THEN $11 ELSE embedding_text_hash END,last_verified_at=now(),updated_at=now() WHERE id=$1::uuid RETURNING id::text",
          11,(const char *const[]){item,term,translation,aliases,description,sources,conf,status,NULL,"",""},&r,error))goto done;
    }else{
        if(!vr_db_transaction_query(tx,
          "INSERT INTO translation_knowledge_items(id,item_type,term,normalized_term,translation,target_lang,domain,aliases,title,content,description,sources,confidence,status,created_by,embedding,embedding_model,embedding_text_hash,last_verified_at)"
          " VALUES(gen_random_uuid(),'term',$1,$2,$3,$4,$5,$6::jsonb,'','',$7,$8::jsonb,$9,$10,'dictionary_import',$11::vector,$12,$13,now()) RETURNING id::text",
          13,(const char *const[]){term,norm,translation,target,domain,aliases,description,sources,conf,status,NULL,"",""},&r,error))goto done;
    }
    const char *out=vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;
    if(!out||strlen(out)!=36)goto done;
    memcpy(item,out,37);vr_db_result_free(r);r=NULL;
    stage="commit";bool committed=vr_db_transaction_commit(tx,error);tx=NULL;
    if(committed){printf("200:{\"knowledge_item_id\":\"%s\"}\n",item);code=200;}
done:
    if(code==500)fprintf(stderr,"fixture transaction failed at %s: %s\n",stage,error->message);
    vr_db_result_free(r);vr_db_result_free(entry);vr_db_result_free(config);
    if(tx)vr_db_transaction_rollback(tx);
    for(size_t i=0;i<14;++i)free(v[i]);
    free(term);free(norm);free(target);free(domain);free(description);free(aliases);free(sources);free(status);free(translation);
    return code;
}
int main(int argc,char **argv){
    const char *flag=getenv("VR_DICTIONARY_TEST_ONLY");
    if(argc!=6||!flag||strcmp(flag,"1")||getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")||
       !disposable_dsn(argv[1])||!hex_exact(argv[2],48))return 2;
    char id[37];if(!uuid(argv[3],id))return 2;
    char *end=NULL;errno=0;double confidence=strtod(argv[5],&end);
    if(!end||end==argv[5]||*end||errno||!isfinite(confidence))return 2;
    vr_db_pool *db=NULL;vr_db_result *marker=NULL;vr_error e;
    if(!vr_db_pool_open(argv[1],1,3,&db,&e))return 2;
    if(!vr_db_query_params(db,"SELECT 1 FROM vr_dictionary_promote_tx_test_marker WHERE token=$1",1,
        (const char *const[]){argv[2]},&marker,&e)||vr_db_result_rows(marker)!=1){
        vr_db_result_free(marker);vr_db_pool_close(db);return 2;
    }
    vr_db_result_free(marker);
    int status=promote(db,id,argv[4],confidence,&e);
    vr_db_pool_close(db);
    if(status!=200)printf("%d:{}\n",status);
    return 0;
}
