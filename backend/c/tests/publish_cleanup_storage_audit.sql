-- Fixture fragment. Prepend WITH event_audit AS MATERIALIZED (<event audit SQL>),
-- using the same $1 event UUID, $2 fixed clock and read-only snapshot.
-- Never update refs, retain_until, workdirs, or an event; paths are DB keys, not files.
eligible AS MATERIALIZED (
  SELECT t.id AS task_id, $2::timestamptz AS as_of
  FROM event_audit a JOIN outbox_events e ON e.id=$1::uuid
  JOIN publish_batches b ON e.aggregate_id=b.id::text JOIN tasks t ON t.id=b.task_id
  WHERE a.jsonb_build_object->>'decision'='review_storage'
),
asset_keys AS MATERIALIZED (
  SELECT DISTINCT a.storage_key FROM eligible e JOIN assets a ON a.task_id=e.task_id
  LIMIT 1001
),
qualified AS MATERIALIZED (
  SELECT e.* FROM eligible e WHERE (SELECT count(*) FROM asset_keys)<=1000
),
latest_raw AS MATERIALIZED (
  SELECT a.storage_key FROM qualified e JOIN assets a ON a.task_id=e.task_id
  WHERE a.kind='video_raw' ORDER BY a.created_at DESC,a.id DESC LIMIT 1
),
inventory AS MATERIALIZED (
  SELECT e.*, k.storage_key, o.state, o.lease_until, o.manual_hold_until, o.retain_until,
    o.checksum_sha256, o.size_bytes, r.owned_refs, r.other_refs,
    EXISTS (SELECT 1 FROM assets a WHERE a.task_id=e.task_id AND a.storage_key=k.storage_key
      AND a.kind::text IN ('video_final','video_dubbed','dubbing_audio','publish_result')) AS protected_asset,
    EXISTS (SELECT 1 FROM assets a WHERE a.task_id<>e.task_id AND a.storage_key=k.storage_key) AS foreign_asset,
    EXISTS (SELECT 1 FROM subtitles s WHERE s.task_id<>e.task_id AND s.storage_key=k.storage_key) AS foreign_subtitle,
    EXISTS (SELECT 1 FROM subtitles s WHERE s.task_id=e.task_id AND s.storage_key=k.storage_key) AS own_subtitle,
    k.storage_key=(SELECT storage_key FROM latest_raw) AND NOT EXISTS (
      SELECT 1 FROM assets a WHERE a.task_id=e.task_id AND a.kind='video_final') AS last_raw,
    split_part(k.storage_key,'/',1) AS prefix, split_part(k.storage_key,'/',2) AS component2,
    split_part(k.storage_key,'/',3) AS component3
  FROM qualified e CROSS JOIN asset_keys k LEFT JOIN storage_objects o USING (storage_key)
  CROSS JOIN LATERAL (
    SELECT count(*) FILTER (WHERE owns_ref) AS owned_refs, count(*) FILTER (WHERE NOT owns_ref) AS other_refs
    FROM (SELECT (r.owner_type='task' AND r.owner_id=e.task_id) OR (r.owner_type='workflow' AND EXISTS (
      SELECT 1 FROM vr2_workflows w WHERE w.id=r.owner_id AND w.task_id=e.task_id
      AND w.state IN ('succeeded','failed','canceled'))) AS owns_ref
      FROM storage_object_refs r WHERE r.storage_key=k.storage_key) refs
  ) r
),
layout AS MATERIALIZED (
  SELECT i.*, CASE
    WHEN prefix='work' AND component3 COLLATE "C" ~ '^audio_[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.wav$' THEN 'audio_wav'
    WHEN prefix='raw' AND component3 COLLATE "C" ~ '^video_[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.[^.]+$' THEN 'video_raw'
    WHEN prefix='raw' AND component3 COLLATE "C" ~ '^metadata_[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.json$' THEN 'metadata_json'
    WHEN prefix='sub' AND component3 COLLATE "C" ~ '^subtitle_zh_[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.srt$' THEN 'subtitle_srt'
    WHEN prefix='sub' AND component3 COLLATE "C" ~ '^subtitle_zh_[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.ass$' THEN 'subtitle_ass'
    WHEN prefix='sub' AND component3 COLLATE "C" ~ '^(subtitle_segments_|segments_)[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.json$' THEN 'segments_json'
    WHEN prefix='final' AND component3 COLLATE "C" ~ '^cover_youtube_[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}\.jpg$' THEN 'cover_image'
  END AS legacy_kind
  FROM inventory i
),
classification AS MATERIALIZED (
  SELECT l.*, CASE
    WHEN octet_length(storage_key)>1024 OR storage_key COLLATE "C" !~ '^[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)+$'
      OR storage_key COLLATE "C" ~ '(^|/)\.\.?(/|$)' THEN 'unsupported_key'
    WHEN protected_asset THEN 'protected_asset_kind'
    WHEN foreign_asset OR foreign_subtitle THEN 'cross_task_business_row'
    WHEN last_raw THEN 'last_raw_without_final'
    WHEN state IS DISTINCT FROM 'live' THEN 'not_registered_live'
    WHEN lease_until>as_of THEN 'object_lease_active'
    WHEN owned_refs=0 THEN 'no_owned_reference'
    WHEN prefix='v2' AND component2 IN ('raw','sub','render','dubbing','artifacts','youtube-meta','subtitles')
      AND component3=task_id::text AND split_part(storage_key,'/',4)<>'' THEN 'native_owned'
    WHEN prefix='v2' THEN 'native_namespace_unqualified'
    WHEN legacy_kind IS NOT NULL AND component2=task_id::text AND split_part(storage_key,'/',4)=''
      AND EXISTS (SELECT 1 FROM assets a WHERE a.task_id=l.task_id AND a.storage_key=l.storage_key
        AND a.kind::text=l.legacy_kind AND a.sha256=l.checksum_sha256 AND a.sha256 COLLATE "C" ~ '^[0-9A-Fa-f]{64}$'
        AND a.size_bytes=l.size_bytes AND a.size_bytes>0
        AND left(a.sha256,16)=left(substring(l.component3 from '[0-9A-Fa-f]{16}_[0-9A-Fa-f]{12}'),16))
      THEN 'legacy_ledger_owned'
    ELSE 'legacy_provenance_unqualified' END AS reason
  FROM layout l
),
objects AS (
  SELECT storage_key, reason, CASE WHEN reason IN ('native_owned','legacy_ledger_owned')
    THEN 'reference_candidate' ELSE 'hold' END AS decision, owned_refs, other_refs,
    CASE WHEN reason IN ('native_owned','legacy_ledger_owned') THEN owned_refs ELSE 0 END AS candidate_refs,
    CASE WHEN reason IN ('native_owned','legacy_ledger_owned') THEN other_refs ELSE owned_refs+other_refs END AS refs_after_candidate,
    true AS asset_row_retained, own_subtitle AS own_subtitle_row_retained,
    CASE WHEN reason IN ('native_owned','legacy_ledger_owned')
      THEN greatest(retain_until,manual_hold_until,as_of+interval '1 hour') END AS projected_min_retain_until
  FROM classification
),
successful_flow AS MATERIALIZED (
  SELECT w.id,e.task_id,e.as_of FROM qualified e JOIN vr2_workflows w ON w.task_id=e.task_id
  WHERE w.state='succeeded' ORDER BY w.generation DESC,w.id DESC LIMIT 1
),
workdirs AS (
  SELECT p.path_key, CASE WHEN d.path_key IS NULL THEN 'registration_candidate'
    WHEN d.task_id<>f.task_id OR w.task_id IS DISTINCT FROM f.task_id THEN 'hold_foreign_workdir'
    WHEN d.state<>'retained' OR d.lease_until>f.as_of THEN 'hold_workdir_state'
    ELSE 'extension_candidate' END AS decision,
    CASE WHEN d.path_key IS NULL THEN f.id ELSE d.workflow_id END AS workflow_id,
    CASE WHEN d.path_key IS NULL THEN f.as_of+interval '1 hour'
      WHEN d.task_id=f.task_id AND w.task_id=f.task_id AND d.state='retained'
        AND (d.lease_until IS NULL OR d.lease_until<=f.as_of)
      THEN greatest(d.due_at,f.as_of+interval '1 hour') END AS projected_due_at
  FROM successful_flow f CROSS JOIN unnest(ARRAY['raw','sub','render','dubbing']) c(category)
  CROSS JOIN LATERAL (SELECT 'v2/'||c.category||'/'||f.task_id::text AS path_key) p
  LEFT JOIN storage_workdirs d ON d.path_key=p.path_key LEFT JOIN vr2_workflows w ON w.id=d.workflow_id
)
SELECT jsonb_build_object(
  'event',a.jsonb_build_object,
  'storage_status',CASE WHEN NOT EXISTS (SELECT 1 FROM eligible) THEN 'event_ineligible'
    WHEN NOT EXISTS (SELECT 1 FROM qualified) THEN 'asset_key_limit' ELSE 'snapshot_only' END,
  'objects',COALESCE((SELECT jsonb_agg(to_jsonb(o) ORDER BY storage_key COLLATE "C") FROM objects o),'[]'),
  'workdirs',COALESCE((SELECT jsonb_agg(to_jsonb(d) ORDER BY path_key COLLATE "C") FROM workdirs d),'[]'),
  'deletion_authorized',false,'read_only',true
) FROM event_audit a;
