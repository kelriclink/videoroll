#include "videoroll/subtitle_dictionary.h"

#include <stdlib.h>
#include <string.h>

/* PostgreSQL JSON aggregation preserves the original arbitrary metadata,
 * tags, aliases and examples. Rust trims only to decide whether a translation
 * is empty, then returns the original untrimmed string. */
static bool query(vr_db_pool *db, const char *sql, int count,
                  const char *const *params, char **response, vr_error *error) {
    vr_db_result *result = NULL;
    *response = NULL;
    if (!vr_db_query_params(db, sql, count, params, &result, error)) return false;
    const char *value = vr_db_result_value(result, 0, 0, NULL);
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
        "FROM (SELECT id,name,slug,description,source_lang,target_lang,format,license,license_url,source_url,"
        "version,attribution,domain,priority,enabled,metadata,entry_count,created_at,updated_at "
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
        " SELECT COALESCE(jsonb_agg(jsonb_build_object("
        "'id',e.id,'source_id',e.source_id,'source_name',e.source_name,'source_slug',e.source_slug,"
        "'source_lang',e.source_lang,'target_lang',e.target_lang,'term',e.term,'normalized_term',e.normalized_term,"
        "'translations',t.translations,'translation',COALESCE(t.translations->>0,''),"
        "'translation_text',e.translation_text,'pos',e.pos,'definition',e.definition,'domain',e.domain,"
        "'tags',e.tags,'aliases',e.aliases,'examples',e.examples,'metadata',e.metadata,'quality',e.quality,"
        "'enabled',e.enabled,'usage_count',e.usage_count,'license',e.license,'license_url',e.license_url,"
        "'source_url',e.source_url,'attribution',e.attribution,'created_at',e.created_at,'updated_at',e.updated_at)"
        " ORDER BY e.priority DESC,e.updated_at DESC),'[]'::jsonb)::text FROM selected e"
        " CROSS JOIN LATERAL (SELECT COALESCE(jsonb_agg(v ORDER BY ord),'[]'::jsonb) AS translations"
        " FROM jsonb_array_elements(CASE WHEN jsonb_typeof(e.translations)='array' THEN e.translations ELSE '[]'::jsonb END)"
        " WITH ORDINALITY AS x(v,ord) WHERE jsonb_typeof(v)='string' AND"
        " btrim(v#>>'{}',U&'\\0009\\000A\\000B\\000C\\000D\\0020\\0085\\00A0\\1680\\2000\\2001\\2002\\2003\\2004\\2005\\2006\\2007\\2008\\2009\\200A\\2028\\2029\\202F\\205F\\3000')<>'') t";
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
