#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_dictionary.h"
#include "videoroll/agent_verification.h"
#include "yyjson.h"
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

/* Rust promote DTO and original missing-key fallback, bounded partial. */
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

#define PROMOTE_TEXT_MAX (1024U*1024U)
#define PROMOTE_ALIAS_MAX (2U*1024U*1024U)
#define PROMOTE_SPACE_SQL "U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000'"
/* Rust decodes whole JSONB Values before promotion. Refuse oversized,
 * unusually deep or potentially non-f64 numeric JSON rather than silently
 * accept a partial projection where serde might reject the full record. */
#define PROMOTE_JSON_SAFE(col) "(CASE WHEN octet_length((" col ")::text)<=2097152 THEN " \
    "NOT jsonb_path_exists((" col "),'strict $.**{64}') AND " \
    "NOT jsonb_path_exists((" col "),'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') ELSE false END)"
static char *promote_trim(const char *s,size_t n){
    size_t start=0,len=0;
    if(!s||n>PROMOTE_TEXT_MAX||memchr(s,0,n)||!vr_management_trim_unicode_space(s,n,&start,&len))return NULL;
    return strndup(s+start,len);
}
static char *promote_trim_text(const char *s){return s?promote_trim(s,strlen(s)):NULL;}
static char *promote_normalize(const char *term){
    size_t n=strlen(term);if(n>PROMOTE_TEXT_MAX)return NULL;
    UErrorCode err=U_ZERO_ERROR;UCaseMap *map=ucasemap_open("",0,&err);char *low=NULL,*out=NULL;
    if(!map||U_FAILURE(err))goto done;
    int32_t required=ucasemap_utf8ToLower(map,NULL,0,term,(int32_t)n,&err);
    if(required<0||required>(int32_t)(3U*PROMOTE_TEXT_MAX)||(err!=U_BUFFER_OVERFLOW_ERROR&&U_FAILURE(err)))goto done;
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
typedef struct {yyjson_mut_doc *doc;yyjson_mut_val *arr;bool failed;size_t charged;} promote_alias_state;
static bool promote_alias_visit(const vr_json_document *doc,vr_json_value value,size_t i,void *ctx){
    (void)i;promote_alias_state *s=ctx;const char *text;size_t n;
    if(!vr_json_value_is_string(doc,value,&text,&n))return true;
    char *trimmed=promote_trim(text,n);
    if(!trimmed){s->failed=true;return false;}
    size_t len=strlen(trimmed);
    if(len){
        if(len+64U>PROMOTE_ALIAS_MAX-s->charged){s->failed=true;free(trimmed);return false;}
        s->charged+=len+64U;
        yyjson_mut_val *v=yyjson_mut_strncpy(s->doc,trimmed,len);
        if(!v||!yyjson_mut_arr_append(s->arr,v))s->failed=true;
    }
    free(trimmed);return !s->failed;
}
static char *promote_aliases_json(const char *raw,vr_error *error){
    vr_json_document *doc=NULL;
    if(!raw||!vr_json_parse(raw,strlen(raw),PROMOTE_ALIAS_MAX,&doc,error))return NULL;
    promote_alias_state a={.doc=yyjson_mut_doc_new(NULL)};
    a.arr=a.doc?yyjson_mut_arr(a.doc):NULL;char *result=NULL;
    if(!a.arr)goto done;
    yyjson_mut_doc_set_root(a.doc,a.arr);
    vr_json_value root=vr_json_root_value(doc);
    if(vr_json_value_is_array(doc,root)&&!vr_json_array_visit(doc,root,promote_alias_visit,&a))goto done;
    if(!a.failed)result=yyjson_mut_write(a.doc,0,NULL);
done:
    yyjson_mut_doc_free(a.doc);vr_json_document_free(doc);return result;
}
static char *promote_sources_json(const char *name,const char *slug,const char *url,const char *license_url,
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
static bool promote_active(const atomic_bool *cancelled,int64_t deadline){
    int64_t now=promote_now_ms();return !promote_cancelled(cancelled)&&now>=0&&now<deadline;
}
/* Restrictive proof of original missing-key OpenAI fallback. All comparisons
 * of configured credential/endpoint happen in PostgreSQL. No raw key or URL
 * is projected, decoded, logged, or passed to a client/model. */
static int promote_no_key_config(vr_db_transaction *tx,char **domain,vr_error *error){
    *domain=NULL;vr_db_result *r=NULL;int status=500;
    static const char sql[]=
        "SELECT COALESCE(jsonb_typeof(value_json)='object' AND " PROMOTE_JSON_SAFE("value_json") " AND "
        "(CASE WHEN jsonb_typeof(value_json->'rag_embedding_provider')='string' THEN "
          "(value_json->>'rag_embedding_provider'='' OR translate(btrim(value_json->>'rag_embedding_provider'," PROMOTE_SPACE_SQL "),"
          "'ABCDEFGHIJKLMNOPQRSTUVWXYZ','abcdefghijklmnopqrstuvwxyz')='openai') "
          "WHEN value_json->'rag_embedding_provider' IS NULL OR jsonb_typeof(value_json->'rag_embedding_provider')='null' THEN true ELSE false END) AND "
        "(value_json->'rag_embedding_openai' IS NULL OR jsonb_typeof(value_json->'rag_embedding_openai') IN ('null','object')) AND "
        "(CASE WHEN jsonb_typeof(value_json#>'{rag_embedding_openai,api_key_enc}')='string' THEN "
          "btrim(value_json#>>'{rag_embedding_openai,api_key_enc}'," PROMOTE_SPACE_SQL ")='' "
          "WHEN value_json#>'{rag_embedding_openai,api_key_enc}' IS NULL OR jsonb_typeof(value_json#>'{rag_embedding_openai,api_key_enc}')='null' THEN true ELSE false END) AND "
        "(CASE WHEN jsonb_typeof(value_json#>'{rag_embedding_openai,base_url}')='string' THEN "
          "(btrim(value_json#>>'{rag_embedding_openai,base_url}'," PROMOTE_SPACE_SQL ")='' OR "
          "rtrim(btrim(value_json#>>'{rag_embedding_openai,base_url}'," PROMOTE_SPACE_SQL "),'/') IN "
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
    *domain=promote_trim_text(raw);status=*domain?200:503;
done:
    vr_db_result_free(r);return status;
}
/* Entry/source and the settings row are already SHARE-locked in this
 * transaction. No-vector write exactly preserves existing embeddings. */
static int promote_no_key_write(vr_db_transaction *tx,const char *entry_id,const char *status_input,size_t status_length,
                         double confidence,const char *rag_domain,const atomic_bool *cancelled,int64_t deadline,
                         char item[37],vr_error *error){
    vr_db_result *r=NULL;
    char *term=NULL,*norm=NULL,*target=NULL,*domain=NULL,*description=NULL,*aliases=NULL,*sources=NULL,*status=NULL,*translation=NULL;
    int code=500;char conf[64];
    static const char select[]=
        "SELECT e.term,e.target_lang,e.domain,e.definition,e.pos,e.aliases::text,e.quality::text,"
        "s.name,s.slug,s.source_url,s.license_url,s.license,s.attribution,t.translation "
        "FROM translation_dictionary_entries e JOIN translation_dictionary_sources s ON s.id=e.source_id "
        "CROSS JOIN LATERAL (SELECT btrim(v#>>'{}'," PROMOTE_SPACE_SQL ") AS translation "
        "FROM jsonb_array_elements(CASE WHEN jsonb_typeof(e.translations)='array' THEN e.translations ELSE '[]'::jsonb END)"
        " WITH ORDINALITY AS x(v,ord) WHERE jsonb_typeof(v)='string' AND btrim(v#>>'{}'," PROMOTE_SPACE_SQL ")<>'' ORDER BY ord LIMIT 1) t "
        "WHERE e.id=$1::uuid AND octet_length(e.term)<=1048576 AND octet_length(e.domain)<=1048576 "
        "AND octet_length(e.definition)<=1048576 AND octet_length(e.pos)<=1048576 AND octet_length(e.aliases::text)<=2097152 "
        "AND octet_length(s.name)<=1048576 AND octet_length(s.slug)<=1048576 AND octet_length(s.source_url)<=1048576 "
        "AND octet_length(s.license_url)<=1048576 AND octet_length(s.license)<=1048576 AND octet_length(s.attribution)<=1048576 "
        "AND octet_length(t.translation)<=1048576";
    if(!promote_active(cancelled,deadline)){code=503;goto done;}
    if(!vr_db_transaction_query(tx,select,1,(const char *const[]){entry_id},&r,error))goto done;
    if(vr_db_result_rows(r)!=1){code=503;goto done;}
    const char *v[14];size_t total=0;
    for(size_t i=0;i<14;++i){
        size_t n=0;v[i]=vr_db_result_value(r,0,i,&n);
        if(!v[i]||n>8U*1024U*1024U-total){code=503;goto done;}
        total+=n;
    }
    translation=promote_trim_text(v[13]);term=promote_trim_text(v[0]);if(!term||!translation)goto done;
    norm=promote_normalize(term);target=promote_trim_text(v[1]);domain=promote_trim_text(v[2]);description=promote_trim_text(v[3]);
    if(!norm||!target||!domain||!description)goto done;
    if(!*target){free(target);target=strdup("zh");}
    if(!*domain){free(domain);domain=strdup(rag_domain);}
    if(!*description){free(description);description=promote_trim_text(v[4]);}
    aliases=promote_aliases_json(v[5],error);sources=promote_sources_json(v[7],v[8],v[9],v[10],v[11],v[12],entry_id);
    status=promote_trim(status_input,status_length);
    if(status&&!*status){free(status);status=strdup("approved");}
    if(!target||!domain||!description||!aliases||!sources||!status)goto done;
    char *end=NULL;double quality=strtod(v[6],&end);
    if(!end||*end||!isfinite(quality))quality=0.;
    double final=fmin(1.,fmax(0.,fmax(quality,confidence)));
    (void)snprintf(conf,sizeof(conf),"%.17g",final);
    vr_db_result_free(r);r=NULL;
    if(!promote_active(cancelled,deadline)){code=503;goto done;}
    if(!vr_db_transaction_query(tx,"SELECT id::text FROM translation_knowledge_items WHERE item_type='term' "
       "AND target_lang=$1 AND domain=$2 AND normalized_term=$3 LIMIT 1 FOR UPDATE",
       3,(const char *const[]){target,domain,norm},&r,error))goto done;
    bool existing=vr_db_result_rows(r)>0;
    if(existing){const char *old=vr_db_result_value(r,0,0,NULL);if(!old||strlen(old)!=36)goto done;memcpy(item,old,37);}
    vr_db_result_free(r);r=NULL;
    if(!promote_active(cancelled,deadline)){code=503;goto done;}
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
    memcpy(item,out,37);code=200;
done:
    vr_db_result_free(r);free(term);free(norm);free(target);free(domain);free(description);free(aliases);free(sources);free(status);free(translation);
    return code;
}
int vr_dictionary_promote_preflight(vr_db_pool *db,pthread_mutex_t *lane,const atomic_bool *cancelled,
                     const char *raw,size_t raw_length,char **response,vr_error *error){
    *response=NULL;vr_error_clear(error);
    vr_json_document *doc=NULL;vr_db_result *result=NULL;vr_db_transaction *tx=NULL;
    bool locked=false;
    char id[37],item[37];double confidence=.85;char *rag_domain=NULL,*success=NULL;
    const char *status_input="approved";size_t status_length=8U;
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
    if(st&&!vr_json_value_is_string(doc,st,&status_input,&status_length))goto invalid;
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
    int64_t now=promote_now_ms();if(now<0)goto done;int64_t deadline=now+3000,hard_deadline=now+30000;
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
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    /* Match original ENTRY_SELECT join and first nonblank actual JSON string:
     * disabled entry/source is still eligible; do not rely on translation_text. */
    if(!vr_db_transaction_query(tx,
       "SELECT EXISTS (SELECT 1 FROM jsonb_array_elements(CASE WHEN jsonb_typeof(e.translations)='array'"
       " THEN e.translations ELSE '[]'::jsonb END) AS x(v) WHERE jsonb_typeof(v)='string' AND"
       " btrim(v#>>'{}'," PROMOTE_SPACE_SQL ")<>''),COALESCE(" PROMOTE_JSON_SAFE("e.translations") " AND "
       PROMOTE_JSON_SAFE("e.aliases") " AND " PROMOTE_JSON_SAFE("e.tags") " AND " PROMOTE_JSON_SAFE("e.examples") " AND " PROMOTE_JSON_SAFE("e.metadata") ",false)"
       " FROM translation_dictionary_entries e JOIN translation_dictionary_sources s ON s.id=e.source_id WHERE e.id=$1::uuid FOR SHARE OF e,s",
       1,(const char *const[]){id},&result,error))goto done;
    if(promote_cancelled(cancelled))goto interrupted;
    if(vr_db_result_rows(result)==0){
        status=404;payload="{\"detail\":\"resource not found: dictionary entry not found\"}";goto done;
    }
    const char *eligible=vr_db_result_value(result,0,0,NULL),*safe_json=vr_db_result_value(result,0,1,NULL);
    if(!eligible||!safe_json)goto done;
    if(strcmp(safe_json,"t")){status=503;payload="{\"detail\":\"dictionary promotion source data exceeds bounds\"}";goto done;}
    if(!strcmp(eligible,"f")){
        status=400;payload="{\"detail\":\"invalid input: dictionary entry has no translation\"}";goto done;
    }
    if(strcmp(eligible,"t"))goto done;
    vr_db_result_free(result);result=NULL;
    /* Presence only; do not read or trim the environment secret. */
    if(getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")!=NULL)goto unsupported;
    if(!promote_active(cancelled,hard_deadline))goto interrupted;
    int config_status=promote_no_key_config(tx,&rag_domain,error);
    if(config_status==501)goto unsupported;
    if(config_status==503)goto interrupted;
    if(config_status!=200)goto done;
    int written=promote_no_key_write(tx,id,status_input,status_length,confidence,rag_domain,cancelled,hard_deadline,item,error);
    if(written==503)goto interrupted;
    if(written!=200)goto done;
    char receipt[80];(void)snprintf(receipt,sizeof(receipt),"{\"knowledge_item_id\":\"%s\"}",item);
    success=strdup(receipt);if(!success)goto done;
    if(!promote_active(cancelled,hard_deadline))goto interrupted;
    if(getenv("SUBTITLE_RAG_EMBEDDING_API_KEY")!=NULL)goto unsupported;
    gate=getenv("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES");
    if(!gate||(strcmp(gate,"true")&&strcmp(gate,"1"))){status=409;payload="{\"detail\":\"conflict: V1 dictionary writes disabled\"}";goto done;}
    bool committed=vr_db_transaction_commit(tx,error);tx=NULL;
    if(committed){status=200;*response=success;success=NULL;}
    goto done;
unsupported:
    status=501;payload="{\"detail\":\"dictionary promotion embedding and persistence are not migrated\"}";goto done;
invalid:
    status=422;payload="{\"detail\":\"invalid dictionary promotion body\"}";goto done;
interrupted:
    status=503;payload="{\"detail\":\"dictionary promotion validation interrupted or busy\"}";
done:
    vr_db_result_free(result);if(tx)vr_db_transaction_rollback(tx);
    if(locked)(void)pthread_mutex_unlock(lane);
    vr_json_document_free(doc);free(rag_domain);free(success);
    if(!*response)*response=strdup(payload);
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
