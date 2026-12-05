-- Preserve the exact language and checksum across an uncertain submission.
ALTER TABLE operation_inbox ADD COLUMN IF NOT EXISTS bili_sync_inflight_lan TEXT;
ALTER TABLE operation_inbox ADD COLUMN IF NOT EXISTS bili_sync_inflight_checksum TEXT;
CREATE OR REPLACE VIEW vr2_bilibili_subtitle_syncs AS
 SELECT id AS publish_job_id, task_id, workflow_id,
  bili_sync_source_key AS source_key,
  bili_sync_source_checksum AS source_checksum,
  bili_sync_aid AS aid,
  bili_sync_bvid AS bvid,
  bili_sync_parts AS expected_parts,
  bili_sync_state AS state,
  bili_sync_submitted AS submitted,
  bili_sync_attempts AS attempts,
  bili_sync_next_attempt_at AS next_attempt_at,
  bili_sync_lease_token AS lease_token,
  bili_sync_lease_until AS lease_until,
  bili_sync_inflight_cid AS inflight_cid,
  bili_sync_last_error AS last_error,
  bili_sync_reference_deadline AS reference_deadline,
  bili_sync_created_at AS created_at, updated_at,
  bili_sync_inflight_lan AS inflight_lan,
  bili_sync_inflight_checksum AS inflight_checksum
 FROM operation_inbox WHERE runtime_engine='rust-v2' AND stage='publish'
  AND bili_sync_state IS NOT NULL
 WITH LOCAL CHECK OPTION;
