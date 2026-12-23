#include "videoroll/subtitle_dictionary.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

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

static bool has_duplicate_known_fields(vr_json_document *body,bool entry) {
    const char *keys[]={"enabled","priority","domain","description"};
    unsigned seen=0;
    vr_json_value root=vr_json_root_value(body);
    for (size_t i=0;i<vr_json_value_size(body,root);++i) {
        const char *key; size_t length; vr_json_value ignored;
        if (!vr_json_object_entry_at(body,root,i,&key,&length,&ignored)) return true;
        for (size_t j=0;j<(entry?1U:4U);++j) {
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
        if (!vr_json_root_is_object(doc) || has_duplicate_known_fields(doc,entry)) goto invalid;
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
