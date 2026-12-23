#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_dictionary.h"
#include "videoroll/agent_verification.h"
#include <math.h>
#include <errno.h>
#include <time.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>

#include "videoroll/json.h"
#include "videoroll/management.h"

#define ENTRY_FIELDS \
"'id',e.id,'source_id',e.source_id,'source_name',e.source_name,'source_slug',e.source_slug," \
"'source_lang',e.source_lang,'target_lang',e.target_lang,'term',e.term,'normalized_term',e.normalized_term," \
"'translations',t.translations,'translation',COALESCE(t.translations->>0,'')," \
"'translation_text',e.translation_text,'pos',e.pos,'definition',e.definition,'domain',e.domain," \
"'tags',e.tags,'aliases',e.aliases,'examples',e.examples,'metadata',e.metadata,'quality',e.quality," \
"'enabled',e.enabled,'usage_count',e.usage_count,'license',e.license,'license_url',e.license_url," \
"'source_url',e.source_url,'attribution',e.attribution,'created_at',e.created_at,'updated_at',e.updated_at"
#define ENTRY_TRANSLATIONS \
" CROSS JOIN LATERAL (SELECT COALESCE(jsonb_agg(v ORDER BY ord),'[]'::jsonb) AS translations" \
" FROM jsonb_array_elements(CASE WHEN jsonb_typeof(e.translations)='array' THEN e.translations ELSE '[]'::jsonb END)" \
" WITH ORDINALITY AS x(v,ord) WHERE jsonb_typeof(v)='string' AND" \
" btrim(v#>>'{}',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')<>'') t"

#define SOURCE_FIELDS "id,name,slug,description,source_lang,target_lang,format,license,license_url,source_url," \
    "version,attribution,domain,priority,enabled,metadata,entry_count,created_at,updated_at"


/* PostgreSQL JSON aggregation preserves the original arbitrary metadata,
 * tags, aliases and examples. Rust trims only to decide whether a translation
 * is empty, then returns the original untrimmed string. */
static bool query(vr_db_pool *db, const char *sql, int count,
                  const char *const *params, char **response, vr_error *error) {
    vr_db_result *result = NULL;
    *response = NULL;
    if (!vr_db_query_params(db, sql, count, params, &result, error)) return false;
    const char *value = vr_db_result_rows(result)>0 ? vr_db_result_value(result, 0, 0, NULL) : NULL;
    if (value) {
        size_t length = strlen(value);
        *response = malloc(length + 1);
        if (*response) memcpy(*response, value, length + 1);
    }
    vr_db_result_free(result);
    if (!*response) {
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "dictionary projection unavailable");
        return false;
    }
    return true;
}

bool vr_dictionary_sources(vr_db_pool *db, const char *enabled, const char *term,
                            const char *limit, char **response, vr_error *error) {
    const char *sql =
        "SELECT COALESCE(jsonb_agg(to_jsonb(row) ORDER BY row.priority DESC,row.updated_at DESC,row.name),'[]'::jsonb)::text "
        "FROM (SELECT " SOURCE_FIELDS " "
        "FROM translation_dictionary_sources WHERE ($1::bool IS NULL OR enabled=$1)"
        " AND ($2::text IS NULL OR name ILIKE ('%'||$2||'%') OR slug ILIKE ('%'||$2||'%')"
        " OR description ILIKE ('%'||$2||'%') OR domain ILIKE ('%'||$2||'%'))"
        " ORDER BY priority DESC,updated_at DESC,name LIMIT $3::bigint) row";
    return query(db,sql,3,(const char *const[]){enabled,term,limit},response,error);
}

bool vr_dictionary_entries(vr_db_pool *db, const char *const filters[8],
                            char **response, vr_error *error) {
    const char *sql =
        "WITH selected AS (SELECT e.*,s.priority,s.name AS source_name,s.slug AS source_slug,"
        "s.license,s.license_url,s.source_url,s.attribution FROM translation_dictionary_entries e"
        " JOIN translation_dictionary_sources s ON s.id=e.source_id"
        " WHERE ($1::uuid IS NULL OR e.source_id=$1)"
        " AND ($2::text IS NULL OR e.term ILIKE ('%'||$2||'%') OR e.translation_text ILIKE ('%'||$2||'%')"
        " OR e.definition ILIKE ('%'||$2||'%') OR e.domain ILIKE ('%'||$2||'%'))"
        " AND ($3::text IS NULL OR e.source_lang=$3) AND ($4::text IS NULL OR e.target_lang=$4)"
        " AND ($5::text IS NULL OR e.domain ILIKE ('%'||$5||'%') OR s.domain ILIKE ('%'||$5||'%'))"
        " AND ($6::bool IS NULL OR e.enabled=$6)"
        " ORDER BY s.priority DESC,e.updated_at DESC LIMIT $7::bigint OFFSET $8::bigint)"
        " SELECT COALESCE(jsonb_agg(jsonb_build_object(" ENTRY_FIELDS ")"
        " ORDER BY e.priority DESC,e.updated_at DESC),'[]'::jsonb)::text FROM selected e"
        ENTRY_TRANSLATIONS;
    return query(db,sql,8,filters,response,error);
}

const char *vr_dictionary_presets(void) {
    return "[{\"key\":\"ecdict\",\"label\":\"ECDICT\",\"name\":\"ECDICT\",\"slug\":\"ecdict\","
           "\"description\":\"Free English to Chinese dictionary database.\","
           "\"source_lang\":\"en\",\"target_lang\":\"zh\",\"format_name\":\"ecdict\","
           "\"license\":\"MIT\",\"license_url\":\"https://github.com/skywind3000/ECDICT/blob/master/LICENSE\","
           "\"source_url\":\"https://github.com/skywind3000/ECDICT\",\"version\":\"\",\"domain\":\"\","
           "\"priority\":80,\"recommended_full_import\":true,\"recommended_max_entries\":0}]";
}

static const char *dictionary_not_found(bool entry) {
    return entry ? "resource not found: dictionary entry not found" :
                   "resource not found: dictionary source not found";
}

static bool copy_result(vr_db_result *result, char **response) {
    const char *value=vr_db_result_rows(result)>0 ? vr_db_result_value(result,0,0,NULL) : NULL;
    if (!value) return false;
    size_t length=strlen(value);
    *response=malloc(length+1);
    if (!*response) return false;
    memcpy(*response,value,length+1);
    return true;
}

static int source_update(vr_db_pool *db, const char *const params[5],char **response,
                         const char **detail, vr_error *error) {
    const bool changed=params[1] || params[2] || params[3] || params[4];
    static const char *select_sql=
        "SELECT to_jsonb(row)::text FROM (SELECT " SOURCE_FIELDS
        " FROM translation_dictionary_sources WHERE id=$1::uuid) row";
    static const char *update_sql=
        "WITH row AS(UPDATE translation_dictionary_sources SET enabled=COALESCE($2::bool,enabled),"
        " priority=COALESCE($3::int,priority),domain=COALESCE($4::text,domain),"
        " description=COALESCE($5::text,description),updated_at=now() WHERE id=$1::uuid"
        " RETURNING " SOURCE_FIELDS ") SELECT to_jsonb(row)::text FROM row";
    vr_db_result *result=NULL;
    if (!vr_db_query_params(db,changed?update_sql:select_sql,changed?5:1,params,&result,error))
        return 500;
    int status=500;
    if (!vr_db_result_rows(result)) {
        *detail=dictionary_not_found(false);
        status=404;
    } else if (copy_result(result,response)) status=200;
    vr_db_result_free(result);
    return status;
}

static int entry_update(vr_db_pool *db, const char *id,const char *enabled,char **response,
                        const char **detail,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *result=NULL;
    unsigned long changed=0;
    int status=500;
    if (!vr_db_transaction_begin(db,&tx,error)) return 500;
    if (!vr_db_transaction_query(tx,"UPDATE translation_dictionary_entries SET enabled=$2::bool,"
                                  "updated_at=now() WHERE id=$1::uuid",2,
                                  (const char *const[]){id,enabled},&result,error)) goto done;
    if (!vr_db_result_affected_rows(result,&changed)) goto done;
    vr_db_result_free(result); result=NULL;
    if (!changed) {
        status=404;
        *detail=dictionary_not_found(true);
        goto done;
    }
    const char *projection=
        "WITH selected AS (SELECT e.*,s.name AS source_name,s.slug AS source_slug,"
        "s.license,s.license_url,s.source_url,s.attribution FROM translation_dictionary_entries e"
        " JOIN translation_dictionary_sources s ON s.id=e.source_id WHERE e.id=$1::uuid)"
        " SELECT jsonb_build_object(" ENTRY_FIELDS ")::text FROM selected e" ENTRY_TRANSLATIONS;
    if (!vr_db_transaction_query(tx,projection,1,&id,&result,error) ||
        !copy_result(result,response)) goto done;
    vr_db_result_free(result); result=NULL;
    bool committed=vr_db_transaction_commit(tx,error);
    tx=NULL;
    if (committed) status=200;
    else { free(*response); *response=NULL; }
done:
    vr_db_result_free(result);
    if (tx) vr_db_transaction_rollback(tx);
    return status;
}

static int dictionary_delete(vr_db_pool *db,bool entry,const char *id,char **response,
                             const char **detail,vr_error *error) {
    vr_db_result *result=NULL;
    unsigned long changed=0;
    /* Allocate before issuing the deletion. */
    const char deleted[]="{\"deleted\":true}";
    char *payload=malloc(sizeof(deleted));
    if (!payload) return 500;
    memcpy(payload,deleted,sizeof(deleted));
    if (!vr_db_query_params(db,entry?"DELETE FROM translation_dictionary_entries WHERE id=$1::uuid":
                               "DELETE FROM translation_dictionary_sources WHERE id=$1::uuid",
                           1,&id,&result,error)) { free(payload); return 500; }
    bool count_ok=vr_db_result_affected_rows(result,&changed);
    vr_db_result_free(result);
    if (count_ok && changed) { *response=payload; return 200; }
    free(payload);
    if (!count_ok) return 500;
    *detail=dictionary_not_found(entry);
    return 404;
}

static bool has_duplicate_known_fields(vr_json_document *body,const char *const *keys,size_t count) {
    unsigned seen=0;
    vr_json_value root=vr_json_root_value(body);
    for (size_t i=0;i<vr_json_value_size(body,root);++i) {
        const char *key; size_t length; vr_json_value ignored;
        if (!vr_json_object_entry_at(body,root,i,&key,&length,&ignored)) return true;
        for (size_t j=0;j<count;++j) {
            unsigned bit=1U<<(unsigned)j;
            if (strlen(keys[j])!=length || memcmp(key,keys[j],length)) continue;
            if (seen&bit) return true;
            seen|=bit;
        }
    }
    return false;
}

int vr_dictionary_write(vr_db_pool *db,bool entry,bool deleting,const char *id,
                        const char *raw,size_t raw_length,char **response,
                        const char **detail,vr_error *error) {
    *response=NULL; *detail="internal server error";
    vr_json_document *doc=NULL;
    char *domain=NULL,*description=NULL;
    const char *params[5]={id,NULL,NULL,NULL,NULL};
    char priority_buf[32];
    int64_t priority=0;
    int status=500;
    if (!deleting) {
        if (!vr_json_parse(raw,raw_length,2U*1024U*1024U,&doc,error)) {
            *detail="invalid JSON request";
            status=400; goto done;
        }
        const char *allowed[]={"enabled","priority","domain","description"};
        if (!vr_json_root_is_object(doc) || has_duplicate_known_fields(doc,allowed,entry?1U:4U)) goto invalid;
        if (vr_json_object_has(doc,"enabled") && !vr_json_object_is_null(doc,"enabled")) {
            bool enabled=false;
            if (!vr_json_object_bool(doc,"enabled",&enabled)) goto invalid;
            params[1]=enabled?"true":"false";
        }
        if (entry && !params[1]) goto invalid;
        if (!entry) {
            if (vr_json_object_has(doc,"priority") && !vr_json_object_is_null(doc,"priority")) {
                if (!vr_json_object_i64(doc,"priority",&priority) || priority<INT32_MIN || priority>INT32_MAX) goto invalid;
                (void)snprintf(priority_buf,sizeof(priority_buf),"%lld",(long long)priority);
                params[2]=priority_buf;
            }
            const char *keys[]={"domain","description"};
            char **outs[]={&domain,&description};
            for (size_t i=0;i<2;++i) {
                if (!vr_json_object_has(doc,keys[i]) || vr_json_object_is_null(doc,keys[i])) continue;
                const char *value; size_t length,start,trimmed;
                if (!vr_json_object_string(doc,keys[i],&value,&length)) goto invalid;
                if (memchr(value,'\0',length)) goto done; /* libpq text parameter cannot carry NUL */
                if (!vr_management_trim_unicode_space(value,length,&start,&trimmed)) goto invalid;
                *outs[i]=malloc(trimmed+1);
                if (!*outs[i]) goto done;
                memcpy(*outs[i],value+start,trimmed); (*outs[i])[trimmed]='\0';
                params[i+3]=*outs[i];
            }
        }
    }
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if (!gate || (strcmp(gate,"true") && strcmp(gate,"1"))) {
        *detail="conflict: V1 dictionary writes disabled";
        status=409; goto done;
    }
    if (!entry && params[2] && (priority< -1000 || priority>1000)) {
        *detail="invalid input: priority out of range";
        status=400; goto done;
    }
    status=deleting ? dictionary_delete(db,entry,id,response,detail,error) :
           entry ? entry_update(db,id,params[1],response,detail,error) :
                   source_update(db,params,response,detail,error);
    goto done;
invalid:
    *detail="invalid dictionary update body"; status=422;
done:
    free(domain); free(description); vr_json_document_free(doc);
    return status;
}

/* Rust splits Unicode whitespace before matching, and lowercases the entire
 * term (including final sigma and multi-codepoint case expansion) before
 * replacing dictionary separators. ICU's root locale provides that mapping. */
static char *dictionary_collapse(const char *text,size_t length,bool separators) {
    if (length>(size_t)INT32_MAX) return NULL;
    char *out=malloc(length+1);
    if (!out) return NULL;
    int32_t offset=0,limit=(int32_t)length;
    size_t used=0; bool pending_space=false;
    while (offset<limit) {
        int32_t start=offset;
        UChar32 c;
        U8_NEXT((const uint8_t *)text,offset,limit,c);
        if (c<0) { free(out); return NULL; }
        if (u_isUWhiteSpace(c) || (separators &&
            (c=='_' || c=='-' || c==':' || c=='/' || c=='|'))) {
            pending_space=used!=0;
            continue;
        }
        if (pending_space) out[used++]=' ';
        pending_space=false;
        size_t width=(size_t)(offset-start);
        memcpy(out+used,text+(size_t)start,width);
        used+=width;
    }
    out[used]='\0';
    return out;
}

static char *dictionary_normalize(const char *term) {
    size_t len=strlen(term);
    if (len>(size_t)INT32_MAX-1) return NULL;
    UErrorCode err=U_ZERO_ERROR;
    UCaseMap *map=ucasemap_open("",0,&err);
    char *lower=NULL,*norm=NULL;
    if (!map || U_FAILURE(err)) goto done;
    int32_t needed=ucasemap_utf8ToLower(map,NULL,0,term,(int32_t)len,&err);
    if (needed<0 || needed==INT32_MAX ||
        (err!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(err))) goto done;
    lower=malloc((size_t)needed+1U);
    if (!lower) goto done;
    err=U_ZERO_ERROR;
    int32_t written=ucasemap_utf8ToLower(map,lower,needed+1,term,(int32_t)len,&err);
    if (U_FAILURE(err) || written!=needed) goto done;
    norm=dictionary_collapse(lower,(size_t)written,true);
done:
    free(lower);
    if (map) ucasemap_close(map);
    return norm;
}

/* This route intentionally has no subtitle-settings write gate in Rust:
 * lookup increments usage_count, returning the BEFORE-increment projection.
 * Hold the same read-committed transaction for the selection and each update;
 * retry/repeated lookup counts again, and any SQL error rolls back all rows. */
static bool lookup_transaction(vr_db_pool *db,const char *const params[8],
                               char **response,vr_error *error) {
    static const char *sql=
        "WITH selected AS (SELECT e.*,s.priority,s.name AS source_name,s.slug AS source_slug,"
        "s.license,s.license_url,s.source_url,s.attribution FROM translation_dictionary_entries e"
        " JOIN translation_dictionary_sources s ON s.id=e.source_id"
        " WHERE s.enabled=TRUE AND e.enabled=TRUE AND e.quality >= $1::double precision"
        " AND e.target_lang=$2::text"
        " AND ($3::text='' OR e.source_lang='' OR e.source_lang=$3)"
        " AND ($4::text='' OR e.domain='' OR e.domain=$4 OR s.domain='' OR s.domain=$4)"
        " AND (($5::bool AND e.normalized_term=$6::text) OR (NOT $5 AND"
        " (e.normalized_term=$6 OR e.term ILIKE $7::text OR e.translation_text ILIKE $7 OR e.definition ILIKE $7)))"
        " ORDER BY CASE WHEN e.normalized_term=$6 THEN 0 ELSE 1 END,"
        "s.priority DESC,e.quality DESC,e.usage_count DESC,e.updated_at DESC LIMIT $8::bigint)"
        " SELECT e.id::text,jsonb_build_object(" ENTRY_FIELDS ")::text FROM selected e"
        ENTRY_TRANSLATIONS
        " ORDER BY CASE WHEN e.normalized_term=$6 THEN 0 ELSE 1 END,"
        "e.priority DESC,e.quality DESC,e.usage_count DESC,e.updated_at DESC";
    vr_db_transaction *tx=NULL;
    vr_db_result *rows=NULL,*updated=NULL;
    char *payload=NULL;
    bool okay=false;
    if (!vr_db_transaction_begin(db,&tx,error)) goto done;
    if (!vr_db_transaction_query(tx,sql,8,params,&rows,error)) goto done;
    size_t count=vr_db_result_rows(rows),capacity=64;
    /* Reserve the complete JSON before mutation; never count a result that
     * cannot fit the existing 4 MiB C HTTP response budget. */
    for (size_t i=0;i<count;++i) {
        size_t length=0;
        if (!vr_db_result_value(rows,i,1,&length) ||
            capacity>=4U*1024U*1024U || length>4U*1024U*1024U-capacity-1U) goto done;
        capacity+=length+1;
    }
    payload=malloc(capacity);
    if (!payload) goto done;
    int prefix=snprintf(payload,capacity,"{\"count\":%zu,\"results\":[",count);
    if (prefix<0 || (size_t)prefix>=capacity) goto done;
    size_t used=(size_t)prefix;
    for (size_t i=0;i<count;++i) {
        const char *id=vr_db_result_value(rows,i,0,NULL);
        size_t length=0;
        const char *json=vr_db_result_value(rows,i,1,&length);
        if (!id || !json) goto done;
        if (i) payload[used++]=',';
        memcpy(payload+used,json,length); used+=length;
        if (!vr_db_transaction_query(tx,"UPDATE translation_dictionary_entries SET usage_count=usage_count+1,"
                 "last_lookup_at=now(),updated_at=now() WHERE id=$1::uuid",1,&id,&updated,error)) goto done;
        vr_db_result_free(updated); updated=NULL;
    }
    memcpy(payload+used,"]}",3);
    vr_db_result_free(rows); rows=NULL;
    okay=vr_db_transaction_commit(tx,error);
    tx=NULL;
    if (okay) { *response=payload; payload=NULL; }
done:
    vr_db_result_free(updated); vr_db_result_free(rows);
    if (tx) vr_db_transaction_rollback(tx);
    free(payload);
    return okay;
}

/* Read-only pre-embedding boundary of Rust promote. Neither config/key nor
 * model is read or invoked; a valid candidate deliberately returns 501. */
static bool promote_uuid(vr_json_document *doc,vr_json_value value,char id[37]){
    const char *text;size_t n;unsigned char bytes[16];
    if(!vr_json_value_is_string(doc,value,&text,&n)||!vr_agent_uuid_parse(text,n,bytes))return false;
    static const char hex[]="0123456789abcdef";size_t at=0;
    for(size_t i=0;i<16;++i){
        if(i==4||i==6||i==8||i==10)id[at++]='-';
        id[at++]=hex[bytes[i]>>4];id[at++]=hex[bytes[i]&15];
    }
    id[at]=0;return true;
}
static bool promote_cancelled(const atomic_bool *cancelled){return cancelled&&atomic_load(cancelled);}
static int64_t promote_now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
int vr_dictionary_promote_preflight(vr_db_pool *db,pthread_mutex_t *lane,const atomic_bool *cancelled,
                     const char *raw,size_t raw_length,char **response,vr_error *error){
    *response=NULL;vr_error_clear(error);
    vr_json_document *doc=NULL;vr_db_result *result=NULL;vr_db_transaction *tx=NULL;
    bool locked=false;
    char id[37];double confidence=.85;
    const char *payload="{\"detail\":\"internal server error\"}";
    int status=500;
    if(promote_cancelled(cancelled))goto interrupted;
    if(!vr_json_parse(raw,raw_length,2U*1024U*1024U,&doc,error)){
        status=400;payload="{\"detail\":\"invalid JSON request\"}";goto done;
    }
    vr_json_value root=vr_json_root_value(doc),uuid=NULL,st=NULL,conf=NULL;bool trailing=false;
    if(vr_json_root_is_object(doc)){
        static const char *const keys[]={"entry_id","status","confidence"};
        for(size_t i=0;i<3;++i)if(vr_json_object_key_count(doc,keys[i])>1)goto invalid;
        uuid=vr_json_object_get_value(doc,root,"entry_id");
        st=vr_json_object_get_value(doc,root,"status");conf=vr_json_object_get_value(doc,root,"confidence");
    }else if(vr_json_value_is_array(doc,root)){
        /* Serde derived structs also accept a positional JSON sequence. */
        size_t n=vr_json_value_size(doc,root);
        if(!n)goto invalid;
        trailing=n>3;
        uuid=vr_json_array_get_value(doc,root,0);
        if(n>1)st=vr_json_array_get_value(doc,root,1);
        if(n>2)conf=vr_json_array_get_value(doc,root,2);
    }else goto invalid;
    if(!promote_uuid(doc,uuid,id))goto invalid;
    if(st){const char *value;size_t n;if(!vr_json_value_is_string(doc,st,&value,&n))goto invalid;}
    if(conf&&!vr_json_value_number(doc,conf,&confidence))goto invalid;
    if(trailing){status=400;payload="{\"detail\":\"invalid JSON request\"}";goto done;}
    const char *gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){
        status=409;payload="{\"detail\":\"conflict: V1 dictionary writes disabled\"}";goto done;
    }
    if(!isfinite(confidence)||confidence<0.||confidence>1.){
        status=400;payload="{\"detail\":\"invalid input: confidence must be between 0 and 1\"}";goto done;
    }
    if(!lane)goto done;
    int64_t now=promote_now_ms();if(now<0)goto done;int64_t deadline=now+3000;
    for(;;){
        if(promote_cancelled(cancelled))goto interrupted;
        int rc=pthread_mutex_trylock(lane);
        if(!rc){locked=true;break;}
        now=promote_now_ms();
        if(rc!=EBUSY||now<0||now>=deadline)goto interrupted;
        const struct timespec pause={.tv_nsec=10000000L};(void)nanosleep(&pause,NULL);
    }
    if(promote_cancelled(cancelled))goto interrupted;
    if(!vr_db_transaction_begin(db,&tx,error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    /* Match original ENTRY_SELECT join and first nonblank actual JSON string:
     * disabled entry/source is still eligible; do not rely on translation_text. */
    if(!vr_db_transaction_query(tx,
       "SELECT EXISTS (SELECT 1 FROM jsonb_array_elements(CASE WHEN jsonb_typeof(e.translations)='array'"
       " THEN e.translations ELSE '[]'::jsonb END) AS x(v) WHERE jsonb_typeof(v)='string' AND"
       " btrim(v#>>'{}',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')<>'')"
       " FROM translation_dictionary_entries e JOIN translation_dictionary_sources s ON s.id=e.source_id WHERE e.id=$1::uuid",
       1,(const char *const[]){id},&result,error))goto done;
    if(promote_cancelled(cancelled))goto interrupted;
    if(vr_db_result_rows(result)==0){
        status=404;payload="{\"detail\":\"resource not found: dictionary entry not found\"}";goto done;
    }
    const char *eligible=vr_db_result_value(result,0,0,NULL);
    if(!eligible)goto done;
    if(!strcmp(eligible,"f")){
        status=400;payload="{\"detail\":\"invalid input: dictionary entry has no translation\"}";goto done;
    }
    if(strcmp(eligible,"t"))goto done;
    status=501;payload="{\"detail\":\"dictionary promotion embedding and persistence are not migrated\"}";goto done;
invalid:
    status=422;payload="{\"detail\":\"invalid dictionary promotion body\"}";goto done;
interrupted:
    status=503;payload="{\"detail\":\"dictionary promotion validation interrupted or busy\"}";
done:
    vr_db_result_free(result);if(tx)vr_db_transaction_rollback(tx);
    if(locked)(void)pthread_mutex_unlock(lane);
    vr_json_document_free(doc);
    *response=strdup(payload);
    return *response?status:500;
}

int vr_dictionary_lookup(vr_db_pool *db,const char *raw,size_t raw_length,
                         char **response,const char **detail,vr_error *error) {
    *response=NULL; *detail="internal server error";
    vr_json_document *doc=NULL;
    char *term=NULL,*norm=NULL,*pattern=NULL,*strings[4]={NULL};
    const char *keys[]={"term","source_lang","target_lang","domain","exact","min_quality","limit"};
    const char *defaults[]={NULL,"","zh",""};
    double quality=0.0;
    int64_t limit=8;
    bool exact=true;
    int status=500;
    if (!vr_json_parse(raw,raw_length,2U*1024U*1024U,&doc,error)) {
        *detail="invalid JSON request"; status=400; goto done;
    }
    if (!vr_json_root_is_object(doc) || has_duplicate_known_fields(doc,keys,7)) goto invalid;
    for (size_t i=0;i<4;++i) {
        if (!vr_json_object_has(doc,keys[i])) {
            if (!defaults[i]) goto invalid;
            continue;
        }
        const char *value; size_t length,start,trimmed;
        if (!vr_json_object_string(doc,keys[i],&value,&length)) goto invalid;
        if (memchr(value,'\0',length)) goto done;
        if (i==0) {
            term=dictionary_collapse(value,length,false);
            if (!term) goto done;
            continue;
        }
        if (!vr_management_trim_unicode_space(value,length,&start,&trimmed)) goto invalid;
        strings[i]=malloc(trimmed+1);
        if (!strings[i]) goto done;
        memcpy(strings[i],value+start,trimmed); strings[i][trimmed]='\0';
    }
    if (vr_json_object_has(doc,"exact") && !vr_json_object_bool(doc,"exact",&exact)) goto invalid;
    if (vr_json_object_has(doc,"min_quality") &&
        !vr_json_value_number(doc,vr_json_object_get_value(doc,vr_json_root_value(doc),"min_quality"),&quality)) goto invalid;
    if (vr_json_object_has(doc,"limit") && !vr_json_object_i64(doc,"limit",&limit)) goto invalid;
    if (quality<0.0) quality=0.0;
    if (quality>1.0) quality=1.0;
    if (limit<1) limit=1;
    if (limit>50) limit=50;
    if (!term[0]) {
        const char empty[]="{\"count\":0,\"results\":[]}";
        *response=malloc(sizeof(empty));
        if (*response) { memcpy(*response,empty,sizeof(empty)); status=200; }
        goto done;
    }
    norm=dictionary_normalize(term);
    if (!norm) goto done;
    size_t term_len=strlen(term);
    pattern=malloc(term_len+3);
    if (!pattern) goto done;
    pattern[0]='%'; memcpy(pattern+1,term,term_len); pattern[term_len+1]='%'; pattern[term_len+2]='\0';
    char quality_buf[64],limit_buf[32];
    (void)snprintf(quality_buf,sizeof(quality_buf),"%.17g",quality);
    (void)snprintf(limit_buf,sizeof(limit_buf),"%lld",(long long)limit);
    const char *dest=strings[2] && strings[2][0]?strings[2]:"zh";
    const char *params[]={quality_buf,dest,strings[1]?strings[1]:"",
        strings[3]?strings[3]:"",exact?"true":"false",norm,pattern,limit_buf};
    if (lookup_transaction(db,params,response,error)) status=200;
    goto done;
invalid:
    *detail="invalid dictionary lookup body"; status=422;
done:
    for (size_t i=0;i<4;++i) free(strings[i]);
    free(term); free(norm); free(pattern); vr_json_document_free(doc);
    return status;
}
