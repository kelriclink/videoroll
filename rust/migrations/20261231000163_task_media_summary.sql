CREATE TABLE IF NOT EXISTS task_media_summary (
    task_id uuid PRIMARY KEY REFERENCES tasks(id) ON DELETE CASCADE,
    storage_key text NOT NULL,
    title text,
    author text,
    duration_seconds integer,
    thumbnail_url text
);
