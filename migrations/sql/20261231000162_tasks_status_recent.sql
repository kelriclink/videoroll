-- no-transaction
-- Reuse the existing production index (backward scan + incremental sort for ties).
CREATE INDEX CONCURRENTLY IF NOT EXISTS ix_tasks_status_created_at ON tasks(status, created_at);
