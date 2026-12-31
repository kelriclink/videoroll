-- Offline maintenance ONLY. Never invoke from worker startup or migrations.
\set ON_ERROR_STOP on
\if :{?approved}
SELECT :'approved'='videoroll-offline-backup-verified' AND current_database()='videoroll'
 AND datcollversion IS DISTINCT FROM pg_database_collation_actual_version(oid)
 AND NOT pg_is_in_recovery() AND current_setting('transaction_read_only')='off'
 AND NOT EXISTS (SELECT FROM pg_stat_activity WHERE datname=current_database() AND pid<>pg_backend_pid()
                 AND backend_type='client backend')
 AS permitted FROM pg_database WHERE datname=current_database() \gset
\if :permitted
SET lock_timeout='5s';
REINDEX (VERBOSE) DATABASE videoroll;
ANALYZE;
SELECT indexrelid::regclass AS investigate FROM pg_index WHERE NOT indisvalid OR NOT indisready;
\echo Inspect warnings, constraints, partitions, materialized views and pagination before manual REFRESH.
\else
\echo Refused: check approval, target, mismatch, connections and primary status.
SELECT 1/0 AS maintenance_refused;
\endif
\else
\echo No approval: no changes. Run collation.sql first.
\endif
