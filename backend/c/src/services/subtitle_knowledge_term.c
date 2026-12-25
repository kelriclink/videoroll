/* Dormant shared no-vector term contract. Source counterparts:
 * subtitle_knowledge_write_v1::Upsert/validate/create/insert and
 * subtitle_dictionary_v1::promote, with intentionally distinct dedupe policy. */
#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_knowledge_term.h"
#include "videoroll/subtitle_embedding_text.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include "yyjson.h"
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define KNOWLEDGE_TEXT_MAX (1024U*1024U)
#define KNOWLEDGE_ALIAS_MAX (2U*1024U*1024U)
#define KNOWLEDGE_SPACE_SQL "U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000'"
/* Rust decodes whole JSONB Values before promotion. Refuse oversized,
 * unusually deep or potentially non-f64 numeric JSON rather than silently
 * accept a partial projection where serde might reject the full record. */
#define KNOWLEDGE_JSON_SAFE(col) "(CASE WHEN octet_length((" col ")::text)<=2097152 THEN " \
    "NOT jsonb_path_exists((" col "),'strict $.**{64}') AND " \
    "NOT jsonb_path_exists((" col "),'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') ELSE false END)"
char *vr_knowledge_term_trim(const char *s,size_t n){
    size_t start=0,len=0;
    if(!s||n>KNOWLEDGE_TEXT_MAX||memchr(s,0,n)||!vr_management_trim_unicode_space(s,n,&start,&len))return NULL;
    return strndup(s+start,len);
}
static char *knowledge_trim_text(const char *s){return s?vr_knowledge_term_trim(s,strlen(s)):NULL;}
char *vr_knowledge_term_normalize(const char *term){
    size_t n=strlen(term);if(n>KNOWLEDGE_TEXT_MAX)return NULL;
    UErrorCode err=U_ZERO_ERROR;UCaseMap *map=ucasemap_open("",0,&err);char *low=NULL,*out=NULL;
    if(!map||U_FAILURE(err))goto done;
    int32_t required=ucasemap_utf8ToLower(map,NULL,0,term,(int32_t)n,&err);
    if(required<0||required>(int32_t)(3U*KNOWLEDGE_TEXT_MAX)||(err!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(err)))goto done;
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
typedef struct {yyjson_mut_doc *doc;yyjson_mut_val *arr;bool failed;size_t charged;} knowledge_alias_state;
static bool knowledge_alias_visit(const vr_json_document *doc,vr_json_value value,size_t i,void *ctx){
    (void)i;knowledge_alias_state *s=ctx;const char *text;size_t n;
    if(!vr_json_value_is_string(doc,value,&text,&n))return true;
    char *trimmed=vr_knowledge_term_trim(text,n);
    if(!trimmed){s->failed=true;return false;}
    size_t len=strlen(trimmed);
    if(len){
        if(len+64U>KNOWLEDGE_ALIAS_MAX-s->charged){s->failed=true;free(trimmed);return false;}
        s->charged+=len+64U;
        yyjson_mut_val *v=yyjson_mut_strncpy(s->doc,trimmed,len);
        if(!v||!yyjson_mut_arr_append(s->arr,v))s->failed=true;
    }
    free(trimmed);return !s->failed;
}
char *vr_knowledge_term_aliases_json(const char *raw,vr_error *error){
    vr_json_document *doc=NULL;
    if(!raw||!vr_json_parse(raw,strlen(raw),KNOWLEDGE_ALIAS_MAX,&doc,error))return NULL;
    knowledge_alias_state a={.doc=yyjson_mut_doc_new(NULL)};
    a.arr=a.doc?yyjson_mut_arr(a.doc):NULL;char *result=NULL;
    if(!a.arr)goto done;
    yyjson_mut_doc_set_root(a.doc,a.arr);
    vr_json_value root=vr_json_root_value(doc);
    if(vr_json_value_is_array(doc,root)&&!vr_json_array_visit(doc,root,knowledge_alias_visit,&a))goto done;
    if(!a.failed)result=yyjson_mut_write(a.doc,0,NULL);
done:
    yyjson_mut_doc_free(a.doc);vr_json_document_free(doc);return result;
}
/* Restrictive proof of original missing-key OpenAI fallback. All comparisons
 * of configured credential/endpoint happen in PostgreSQL. No raw key or URL
 * is projected, decoded, logged, or passed to a client/model. */
int vr_knowledge_no_key_config(vr_db_transaction *tx,char **domain,vr_error *error){
    *domain=NULL;
    if(getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")!=NULL)return 501;
    vr_db_result *r=NULL;int status=500;
    static const char sql[]=
        "SELECT COALESCE(jsonb_typeof(value_json)='object' AND " KNOWLEDGE_JSON_SAFE("value_json") " AND "
        "(CASE WHEN jsonb_typeof(value_json->'rag_embedding_provider')='string' THEN "
          "(value_json->>'rag_embedding_provider'='' OR translate(btrim(value_json->>'rag_embedding_provider'," KNOWLEDGE_SPACE_SQL "),"
          "'ABCDEFGHIJKLMNOPQRSTUVWXYZ','abcdefghijklmnopqrstuvwxyz')='openai') "
          "WHEN value_json->'rag_embedding_provider' IS NULL OR jsonb_typeof(value_json->'rag_embedding_provider')='null' THEN true ELSE false END) AND "
        "(value_json->'rag_embedding_openai' IS NULL OR jsonb_typeof(value_json->'rag_embedding_openai') IN ('null','object')) AND "
        "(CASE WHEN jsonb_typeof(value_json#>'{rag_embedding_openai,api_key_enc}')='string' THEN "
          "btrim(value_json#>>'{rag_embedding_openai,api_key_enc}'," KNOWLEDGE_SPACE_SQL ")='' "
          "WHEN value_json#>'{rag_embedding_openai,api_key_enc}' IS NULL OR jsonb_typeof(value_json#>'{rag_embedding_openai,api_key_enc}')='null' THEN true ELSE false END) AND "
        "(CASE WHEN jsonb_typeof(value_json#>'{rag_embedding_openai,base_url}')='string' THEN "
          "(btrim(value_json#>>'{rag_embedding_openai,base_url}'," KNOWLEDGE_SPACE_SQL ")='' OR "
          "rtrim(btrim(value_json#>>'{rag_embedding_openai,base_url}'," KNOWLEDGE_SPACE_SQL "),'/') IN "
          "('https://api.openai.com','https://api.openai.com/v1','https://api.openai.com/v1/embeddings','http://127.0.0.1:1/v1')) "
          "WHEN value_json#>'{rag_embedding_openai,base_url}' IS NULL OR jsonb_typeof(value_json#>'{rag_embedding_openai,base_url}')='null' THEN true ELSE false END),false),"
        "CASE WHEN jsonb_typeof(value_json->'rag_domain')='string' THEN CASE WHEN octet_length(value_json->>'rag_domain')<=1048576 THEN value_json->>'rag_domain' ELSE NULL END ELSE '' END "
        "FROM app_settings WHERE key='subtitle.translate' FOR SHARE";
    if(!vr_db_transaction_query(tx,sql,0,NULL,&r,error))goto done;
    /* Absence of a row cannot be pinned against settings insertion safely. */
    if(vr_db_result_rows(r)!=1){status=501;goto done;}
    const char *allowed=vr_db_result_value(r,0,0,NULL);
    if(!allowed||strcmp(allowed,"t")){status=501;goto done;}
    const char *raw=vr_db_result_value(r,0,1,NULL);
    if(!raw){status=503;goto done;}
    *domain=knowledge_trim_text(raw);status=*domain?200:503;
done:
    vr_db_result_free(r);return status;
}

void vr_knowledge_term_row_clear(vr_knowledge_term_row *row){
    if(!row)return;
    free(row->kind);free(row->term);free(row->normalized);free(row->translation);free(row->target_lang);
    free(row->domain);free(row->aliases_json);free(row->title);free(row->content);free(row->description);
    free(row->sources_json);free(row->status);free(row->created_by);free(row->embedding_text);memset(row,0,sizeof(*row));
}
typedef struct {const char *s;size_t n;} field_text;
static bool typed_alias(const vr_json_document *doc,vr_json_value v,size_t i,void *ctx){
    (void)i;(void)ctx;const char *s;size_t n;
    return vr_json_value_is_string(doc,v,&s,&n);
}
static bool typed_source(const vr_json_document *doc,vr_json_value v,size_t i,void *ctx){
    (void)i;(void)ctx;return vr_json_value_is_object(doc,v);
}
static bool blank(field_text v){
    size_t start,n;return !vr_management_trim_unicode_space(v.s,v.n,&start,&n)||!n;
}
static bool eq(field_text v,const char *s){return v.n==strlen(s)&&memcmp(v.s,s,v.n)==0;}
static char *trim_or(field_text v,const char *fallback){
    char *s=vr_knowledge_term_trim(v.s,v.n);
    if(s&&!*s){free(s);s=strdup(fallback);}return s;
}
static char *aliases_value(const vr_json_document *doc,vr_json_value v){
    if(!v)return strdup("[]");
    knowledge_alias_state a={.doc=yyjson_mut_doc_new(NULL)};
    a.arr=a.doc?yyjson_mut_arr(a.doc):NULL;char *result=NULL;
    if(!a.arr)goto done;
    yyjson_mut_doc_set_root(a.doc,a.arr);
    if(vr_json_array_visit(doc,v,knowledge_alias_visit,&a)&&!a.failed)result=yyjson_mut_write(a.doc,0,NULL);
done:
    yyjson_mut_doc_free(a.doc);return result;
}
/* A typed outer Upsert and its sources Vec consume two serde recursion
 * levels. Only sources contain recursive serde_json::Value; unknown DTO
 * fields are ignored instead of materialized as a Value. */
static bool source_depth(yyjson_val *v,unsigned ancestors){
    if(!yyjson_is_arr(v)&&!yyjson_is_obj(v))return true;
    if(ancestors>=127U)return false;
    size_t i,n;yyjson_val *key,*item;
    if(yyjson_is_arr(v)){
        yyjson_arr_foreach(v,i,n,item)if(!source_depth(item,ancestors+1U))return false;
    }else{
        yyjson_obj_foreach(v,i,n,key,item)if(!source_depth(item,ancestors+1U))return false;
    }
    return true;
}
/* Parse numeric lexemes raw before the ordinary yyjson reader can turn
 * -0 into 0 or canonicalize a real with different serde rounding.
 * Only signed/unsigned 64-bit integers are qualified for persistence.
 * JSONB resolves plain duplicate keys last-wins, like serde Value;
 * reject NUL even in overwritten keys/values to avoid PG parse errors. */
static bool source_exact(yyjson_val *v){
    if(yyjson_is_raw(v)){
        const char *s=yyjson_get_raw(v);size_t n=yyjson_get_len(v),i=0;
        if(!s||!n)return false;
        bool neg=s[0]=='-';if(neg)++i;
        uint64_t x=0,max=neg?(uint64_t)INT64_MAX+1U:UINT64_MAX;
        if(i==n)return false;
        for(;i<n;++i){
            if(s[i]<'0'||s[i]>'9')return false;
            unsigned d=(unsigned)(s[i]-'0');
            if(x>(max-d)/10U)return false;
            x=x*10U+d;
        }
        return !neg||x!=0;
    }
    if(yyjson_is_str(v))return !memchr(yyjson_get_str(v),0,yyjson_get_len(v));
    size_t i,n;yyjson_val *key,*item;
    if(yyjson_is_arr(v)){
        yyjson_arr_foreach(v,i,n,item)if(!source_exact(item))return false;
    }else if(yyjson_is_obj(v)){
        yyjson_obj_foreach(v,i,n,key,item)if(!source_exact(key)||!source_exact(item))return false;
    }
    return true;
}
typedef struct {vr_embedding_text_span *spans;size_t count;} raw_aliases;
static bool raw_alias_visit(const vr_json_document *doc,vr_json_value v,size_t i,void *ctx){
    raw_aliases *a=ctx;const char *s;size_t n;
    if(i>=a->count||!vr_json_value_is_string(doc,v,&s,&n))return false;
    a->spans[i]=(vr_embedding_text_span){s,n};return true;
}
static int prepare(const char *raw,size_t length,vr_knowledge_term_row *row,bool embed,
                   const char **detail,vr_error *error){
    if(!row||!detail)return 500;
    memset(row,0,sizeof(*row));*detail="internal server error";vr_error_clear(error);
    vr_json_document *doc=NULL;yyjson_doc *lexical=NULL;yyjson_val *raw_sources=NULL;int status=500;
    static const char *const keys[]={"item_type","target_lang","term","translation","domain","aliases","title","content",
                                     "description","sources","confidence","status","created_by"};
    static const char *const defaults[]={"term","zh","","","",NULL,"","","",NULL,NULL,"approved","manual"};
    field_text text[13]={0};vr_json_value values[13]={0};double confidence=1.;
    bool trailing=false;
    if(!vr_json_parse(raw,length,2U*1024U*1024U,&doc,error)){
        status=400;*detail="invalid JSON request";goto done;
    }
    vr_json_value root=vr_json_root_value(doc);
    if(vr_json_root_is_object(doc)){
        for(size_t i=0;i<13;++i){
            if(vr_json_object_key_count(doc,keys[i])>1)goto invalid;
            values[i]=vr_json_object_get_value(doc,root,keys[i]);
        }
    }else if(vr_json_value_is_array(doc,root)){
        size_t n=vr_json_value_size(doc,root);trailing=n>13;
        for(size_t i=0;i<13&&i<n;++i)values[i]=vr_json_array_get_value(doc,root,i);
    }else goto invalid;
    for(size_t i=0;i<13;++i){
        if(defaults[i]){
            if(values[i]){
                if(!vr_json_value_is_string(doc,values[i],&text[i].s,&text[i].n))goto invalid;
            }else text[i]=(field_text){defaults[i],strlen(defaults[i])};
        }
    }
    if(values[5]&&(!vr_json_value_is_array(doc,values[5])||
       !vr_json_array_visit(doc,values[5],typed_alias,NULL)))goto invalid;
    if(values[9]&&!vr_json_value_is_array(doc,values[9]))goto invalid;
    if(values[10]&&!vr_json_value_number(doc,values[10],&confidence))goto invalid;
    if(trailing){status=400;*detail="invalid JSON request";goto done;}
    if(values[9]){
        lexical=yyjson_read(raw,length,YYJSON_READ_NUMBER_AS_RAW);
        if(!lexical){status=400;*detail="invalid JSON request";goto done;}
        yyjson_val *r=yyjson_doc_get_root(lexical);
        raw_sources=yyjson_is_obj(r)?yyjson_obj_get(r,"sources"):yyjson_arr_get(r,9U);
        if(!yyjson_is_arr(raw_sources)){status=422;*detail="invalid knowledge upsert body";goto done;}
        if(!source_depth(raw_sources,1U)){status=400;*detail="invalid JSON request";goto done;}
    }
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){
        status=409;*detail="conflict: V1 knowledge writes disabled";goto done;
    }
    bool term=eq(text[0],"term"),document=eq(text[0],"document");
    status=400;
    if(!term&&!document){*detail="invalid input: item_type must be term or document";goto done;}
    if(term&&blank(text[2])){*detail="invalid input: term is required for term items";goto done;}
    if(term&&blank(text[3])){*detail="invalid input: translation is required for term items";goto done;}
    if(document&&blank(text[6])&&blank(text[7])){*detail="invalid input: title or content is required for document items";goto done;}
    if(!isfinite(confidence)||confidence<0.||confidence>1.){*detail="invalid input: confidence must be between 0 and 1";goto done;}
    if(values[9]&&!vr_json_array_visit(doc,values[9],typed_source,NULL)){*detail="invalid input: sources must contain objects";goto done;}
    if(raw_sources&&!source_exact(raw_sources)){
        status=501;*detail="knowledge source serialization is not qualified";goto done;
    }
    status=500;*detail="internal server error";
    row->kind=strdup(term?"term":"document");row->target_lang=trim_or(text[1],"zh");
    row->term=vr_knowledge_term_trim(text[2].s,text[2].n);row->translation=vr_knowledge_term_trim(text[3].s,text[3].n);
    row->domain=vr_knowledge_term_trim(text[4].s,text[4].n);
    row->aliases_json=aliases_value(doc,values[5]);
    row->title=vr_knowledge_term_trim(text[6].s,text[6].n);row->content=vr_knowledge_term_trim(text[7].s,text[7].n);
    row->description=vr_knowledge_term_trim(text[8].s,text[8].n);
    if(values[9]){
        size_t n=0;
        if(!vr_json_value_write(doc,values[9],2U*1024U*1024U,&row->sources_json,&n,error))goto done;
    }else row->sources_json=strdup("[]");
    row->status=trim_or(text[11],"approved");row->created_by=trim_or(text[12],"manual");row->confidence=confidence;
    row->normalized=row->term?vr_knowledge_term_normalize(row->term):NULL;
    if(!row->kind||!row->target_lang||!row->term||!row->translation||!row->domain||!row->aliases_json||
       !row->title||!row->content||!row->description||!row->sources_json||!row->status||!row->created_by||!row->normalized)goto done;
    if(embed){
        vr_embedding_text_fields fields={
            .kind={text[0].s,text[0].n},.term={text[2].s,text[2].n},
            .translation={text[3].s,text[3].n},.domain={text[4].s,text[4].n},
            .title={text[6].s,text[6].n},.content={text[7].s,text[7].n},
            .description={text[8].s,text[8].n}};
        raw_aliases aliases={.count=values[5]?vr_json_value_size(doc,values[5]):0U};
        if(aliases.count>VR_EMBEDDING_TEXT_MAX_ALIASES){
            status=501;*detail="knowledge embedding aliases exceed qualified bound";goto done;}
        aliases.spans=aliases.count?calloc(aliases.count,sizeof(*aliases.spans)):NULL;
        if(aliases.count&&!aliases.spans)goto done;
        bool ok=(!aliases.count||vr_json_array_visit(doc,values[5],raw_alias_visit,&aliases))&&
            vr_subtitle_embedding_text(&fields,aliases.spans,aliases.count,VR_EMBEDDING_ALIASES_CREATE,
              &row->embedding_text,&row->embedding_text_length,row->embedding_text_hash);
        free(aliases.spans);
        if(!ok){status=501;*detail="knowledge embedding text exceeds qualified bound";goto done;}
    }
    status=200;*detail=NULL;goto done;
invalid:
    status=422;*detail="invalid knowledge upsert body";
done:
    if(status!=200)vr_knowledge_term_row_clear(row);
    yyjson_doc_free(lexical);vr_json_document_free(doc);return status;
}
int vr_knowledge_term_prepare(const char *raw,size_t length,vr_knowledge_term_row *row,
                              const char **detail,vr_error *error){
    return prepare(raw,length,row,false,detail,error);
}
int vr_knowledge_item_prepare_embedding(const char *raw,size_t length,vr_knowledge_term_row *row,
                              const char **detail,vr_error *error){
    return prepare(raw,length,row,true,detail,error);
}
int64_t vr_knowledge_term_now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
bool vr_knowledge_term_active(const atomic_bool *cancelled,int64_t deadline){
    int64_t now=vr_knowledge_term_now_ms();
    return !(cancelled&&atomic_load(cancelled))&&now>=0&&now<deadline;
}
static int write_row(vr_db_transaction *tx,const vr_knowledge_term_row *row,
                        vr_knowledge_term_policy policy,bool extended,const char *literal,
                        const char *model,const char *hash,const atomic_bool *cancelled,int64_t deadline,
                        char id[37],vr_error *error){
    vr_db_result *r=NULL;char *key=NULL;int code=500;char conf[64];
    if(!tx||!row||!id||!row->kind||
       (strcmp(row->kind,"term")&&(!extended||strcmp(row->kind,"document")||policy!=VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE))||
       (policy!=VR_KNOWLEDGE_TERM_DICTIONARY_DEDUPE&&policy!=VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE)||
       !row->term||!row->normalized||!row->translation||!row->target_lang||!row->domain||!row->aliases_json||
       !row->title||!row->content||!row->description||!row->sources_json||!row->status||!row->created_by||
       !isfinite(row->confidence)||row->confidence<0.||row->confidence>1.)return 500;
    id[0]=0;
    if(!vr_knowledge_term_active(cancelled,deadline)){code=503;goto done;}
    bool dedupe=!strcmp(row->kind,"term")&&(policy==VR_KNOWLEDGE_TERM_DICTIONARY_DEDUPE||row->normalized[0]);
    if(policy==VR_KNOWLEDGE_TERM_ADVISORY_DEDUPE&&dedupe){
        size_t l=strlen(row->target_lang),d=strlen(row->domain),n=strlen(row->normalized);
        if(l>KNOWLEDGE_TEXT_MAX||d>KNOWLEDGE_TEXT_MAX||n>3U*KNOWLEDGE_TEXT_MAX){code=503;goto done;}
        size_t size=l+d+n+3U;
        key=malloc(size);if(!key)goto done;
        (void)snprintf(key,size,"%s:%s:%s",row->target_lang,row->domain,row->normalized);
        if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){key},&r,error))goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!vr_knowledge_term_active(cancelled,deadline)){code=503;goto done;}
    bool existing=false;
    if(dedupe){
        if(!vr_db_transaction_query(tx,"SELECT id::text FROM translation_knowledge_items WHERE item_type='term' "
           "AND target_lang=$1 AND domain=$2 AND normalized_term=$3 LIMIT 1 FOR UPDATE",
           3,(const char *const[]){row->target_lang,row->domain,row->normalized},&r,error))goto done;
        existing=vr_db_result_rows(r)>0;
        if(existing){const char *old=vr_db_result_value(r,0,0,NULL);if(!old||strlen(old)!=36)goto done;memcpy(id,old,37);}
        vr_db_result_free(r);r=NULL;
    }
    if(!vr_knowledge_term_active(cancelled,deadline)){code=503;goto done;}
    (void)snprintf(conf,sizeof(conf),"%.17g",row->confidence);
    if(existing){
        if(!vr_db_transaction_query(tx,
          "UPDATE translation_knowledge_items SET term=$2,translation=$3,aliases=$4::jsonb,title=$5,content=$6,"
          "description=$7,sources=$8::jsonb,confidence=$9,status=$10,created_by=$11,"
          "embedding=COALESCE($12::vector,embedding),embedding_model=CASE WHEN $13::text<>'' THEN $13 ELSE embedding_model END,"
          "embedding_text_hash=CASE WHEN $14::text<>'' THEN $14 ELSE embedding_text_hash END,last_verified_at=now(),updated_at=now() WHERE id=$1::uuid RETURNING id::text",
          14,(const char *const[]){id,row->term,row->translation,row->aliases_json,row->title,row->content,row->description,row->sources_json,conf,row->status,row->created_by,literal,model,hash},&r,error))goto done;
    }else if(!strcmp(row->kind,"document")){
        if(!vr_db_transaction_query(tx,
          "INSERT INTO translation_knowledge_items(id,item_type,term,normalized_term,translation,target_lang,domain,aliases,title,content,description,sources,confidence,status,created_by,embedding,embedding_model,embedding_text_hash,last_verified_at)"
          " VALUES(gen_random_uuid(),'document',$1,$2,$3,$4,$5,$6::jsonb,$7,$8,$9,$10::jsonb,$11,$12,$13,$14::vector,$15,$16,now()) RETURNING id::text",
          16,(const char *const[]){row->term,row->normalized,row->translation,row->target_lang,row->domain,row->aliases_json,row->title,row->content,row->description,row->sources_json,conf,row->status,row->created_by,literal,model,hash},&r,error))goto done;
    }else{
        if(!vr_db_transaction_query(tx,
          "INSERT INTO translation_knowledge_items(id,item_type,term,normalized_term,translation,target_lang,domain,aliases,title,content,description,sources,confidence,status,created_by,embedding,embedding_model,embedding_text_hash,last_verified_at)"
          " VALUES(gen_random_uuid(),'term',$1,$2,$3,$4,$5,$6::jsonb,$7,$8,$9,$10::jsonb,$11,$12,$13,$14::vector,$15,$16,now()) RETURNING id::text",
          16,(const char *const[]){row->term,row->normalized,row->translation,row->target_lang,row->domain,row->aliases_json,row->title,row->content,row->description,row->sources_json,conf,row->status,row->created_by,literal,model,hash},&r,error))goto done;
    }
    const char *out=vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;
    if(!out||strlen(out)!=36)goto done;
    memcpy(id,out,37);code=200;
done:
    vr_db_result_free(r);free(key);
    if(code!=200)id[0]=0;
    return code;
}

int vr_knowledge_term_write_no_vector(vr_db_transaction *tx,const vr_knowledge_term_row *row,
                        vr_knowledge_term_policy policy,const atomic_bool *cancelled,int64_t deadline,
                        char id[37],vr_error *error){
    return write_row(tx,row,policy,false,NULL,"","",cancelled,deadline,id,error);
}
int vr_knowledge_item_write_embedding(vr_db_transaction *tx,const vr_knowledge_term_row *row,
    vr_knowledge_term_policy policy,const vr_embedding_vector *vector,const char *model_key,
    const char *hash,const atomic_bool *cancelled,int64_t deadline,char id[37],vr_error *error){
    if(id)id[0]=0;
#if !defined(VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES) || VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES != 1 || \
    !defined(VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS) || VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS != 1
    (void)tx;(void)row;(void)policy;(void)vector;(void)model_key;(void)hash;(void)cancelled;(void)deadline;
    vr_error_set(error,VR_ERROR_UNAVAILABLE,"knowledge vector writes are not qualified");return 501;
#else
    if(!row||!row->kind||!model_key||!hash)return 500;
    if(!vector&&(strcmp(row->kind,"term")||*model_key||*hash))return 501;
    if(vector){
        if(!*model_key||strlen(hash)!=64U||strspn(hash,"0123456789abcdef")!=64U)return 500;
    }
    char *literal=NULL;
    if(vector&&!vr_subtitle_embedding_vector_literal(vector,&literal,error))return 501;
    int status=write_row(tx,row,policy,true,literal,model_key,hash,cancelled,deadline,id,error);
    free(literal);return status;
#endif
}
