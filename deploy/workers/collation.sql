\set ON_ERROR_STOP on
BEGIN READ ONLY;
SET LOCAL statement_timeout='30s';
SET LOCAL search_path=pg_catalog;
SELECT datname, datcollate, datctype, datcollversion,
 pg_database_collation_actual_version(oid) AS actual, pg_size_pretty(pg_database_size(oid)) AS db_size
FROM pg_database WHERE datname=current_database();
SELECT oid::regcollation, collversion, pg_collation_actual_version(oid) AS actual
FROM pg_collation WHERE collversion IS NOT NULL AND collversion IS DISTINCT FROM pg_collation_actual_version(oid);
-- Superset: include explicit collations and expressions/predicates even on non-text keys.
WITH inventory AS (
 SELECT i.indexrelid::regclass AS idx, i.indrelid::regclass AS tbl, i.indisunique, i.indisvalid,
   'default'::regcollation::oid=ANY(i.indcollation) AS default_key,
   i.indexprs IS NOT NULL OR i.indpred IS NOT NULL AS computed_or_partial,
   pg_relation_size(i.indexrelid) AS bytes
 FROM pg_index i JOIN pg_class c ON c.oid=i.indrelid JOIN pg_namespace n ON n.oid=c.relnamespace
 WHERE n.nspname NOT IN ('pg_catalog','information_schema') AND n.nspname !~ '^pg_(toast|temp)'
   AND (i.indexprs IS NOT NULL OR i.indpred IS NOT NULL OR NOT i.indisvalid OR 0<>ANY(i.indcollation))
)
SELECT count(*) OVER () AS candidates, count(*) FILTER (WHERE default_key) OVER () AS default_keys,
 count(*) FILTER (WHERE indisunique) OVER () AS unique_candidates,
 pg_size_pretty(sum(bytes) OVER ()) AS candidate_size, * FROM inventory ORDER BY bytes DESC,idx;
SELECT relid::regclass AS table_name, pg_get_partkeydef(relid) AS partition_key
FROM (SELECT partrelid AS relid FROM pg_partitioned_table) p;
SELECT schemaname, matviewname FROM pg_matviews;
COMMIT;
