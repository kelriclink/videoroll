#!/usr/bin/env python3
"""Per-event reference and workdir projection; no writes except synthetic seeding."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from uuid import UUID

from knowledge_canonical_get_differential import Fixture, PATH, namespace_check
from publish_cleanup_event_audit import AS_OF, DUE, FINISH, snapshot

BASE = Path(__file__).parent
HOUR = '2025-01-02T13:00:00+00:00'
KEEP = '2025-01-04T12:00:00+00:00'
LATER = '2025-01-05T12:00:00+00:00'
SHA = '0123456789abcdef' * 4


def uid(i):
    return str(UUID(int=i))


def verify(f):
    main, other, no_final, gated, too_many, acked, cap, dirs_only = map(uid, range(100, 108))
    old, newest, failed, foreign, canceled, dirs_flow = map(uid, range(200, 206))
    seeds, check = [], {}

    def scenario(task, batch, event, patch=''):
        seeds.append(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
          VALUES('{task}','local','own','published','rust');
          INSERT INTO publish_batches(id,task_id,state,expected_targets,finished_at)
          VALUES('{batch}','{task}','succeeded','[{{"platform":"bilibili"}}]',{FINISH});
          INSERT INTO outbox_events(id,event_type,aggregate_type,aggregate_id,task_name,args_json,status,operation_key,available_at)
          VALUES('{event}','publish.cleanup','publish_batch','{batch}','rust.publish.cleanup',
                 jsonb_build_object('args',jsonb_build_array('{task}','{batch}')),
                 'native_pending','publish-cleanup:{batch}',{DUE});{patch}""")
        return event

    e_main = scenario(main, uid(300), uid(400))
    e_raw = scenario(no_final, uid(301), uid(401))
    e_wait = scenario(gated, uid(302), uid(402), f"UPDATE outbox_events SET available_at={AS_OF}+interval '1 second' WHERE id='{uid(402)}';")
    e_limit = scenario(too_many, uid(303), uid(403))
    e_ack = scenario(acked, uid(304), uid(404), f"UPDATE publish_batches SET cleanup_enqueued_at={DUE} WHERE id='{uid(304)}';")
    e_cap = scenario(cap, uid(305), uid(405))
    e_dirs = scenario(dirs_only, uid(306), uid(406))
    seeds.append(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
      VALUES('{other}','local','own','published','rust');
      INSERT INTO vr2_workflows(id,task_id,generation,state,current_stage) VALUES
      ('{old}','{main}',1,'succeeded','cleanup'),('{newest}','{main}',2,'succeeded','cleanup'),
      ('{failed}','{main}',3,'failed','cleanup'),('{foreign}','{other}',1,'succeeded','cleanup'),
      ('{canceled}','{main}',4,'canceled','cleanup'),('{dirs_flow}','{dirs_only}',1,'succeeded','cleanup');
      INSERT INTO app_settings(key,value_json) VALUES ('storage.retention','{{"asset_ttl_days":0}}');""")

    def asset(key, task=main, kind='audio_wav', sha=SHA, size=20, id_sql='gen_random_uuid()', created=DUE):
        seeds.append(f"""INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes,created_at)
            VALUES({id_sql},'{task}','{kind}','{key}','{sha}',{size},{created});""")

    def ref(key, owner_type, owner, role):
        seeds.append(f"INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','{owner_type}','{owner}','{role}');")

    def media(key, reason, *, owned=1, foreign_refs=0, kind='audio_wav', state='live', task=main,
              retain=DUE, hold='NULL', lease='NULL', projected=HOUR, asset_present=True, registered=True,
              registry_sha=SHA, registry_size=20, identity=None, subtitle=None):
        if asset_present:
            asset(key, task=task, kind=kind, **(identity or {}))
        if registered:
            seeds.append(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until,manual_hold_until,lease_until)
              VALUES('{key}','{registry_sha}',{registry_size},'{state}',{retain},{hold},{lease});""")
        own = [('task', task), ('workflow', old), ('workflow', failed), ('workflow', canceled), ('task', task)]
        others = [('workflow', foreign), ('fixture-other', task), ('workflow', uid(990)), ('task', other)]
        assert owned <= len(own) and foreign_refs <= len(others)
        for label, values in [('owned', own[:owned]), ('other', others[:foreign_refs])]:
            for i, (owner_type, owner) in enumerate(values):
                ref(key, owner_type, owner, f'{label}-{i}')
        if subtitle:
            seeds.append(f"INSERT INTO subtitles(id,task_id,format,storage_key) VALUES(gen_random_uuid(),'{subtitle}','srt','{key}');")
        if asset_present:
            candidate = reason in {'native_owned', 'legacy_ledger_owned'}
            check[key] = {'storage_key': key, 'reason': reason, 'decision': 'reference_candidate' if candidate else 'hold',
                          'owned_refs': owned, 'other_refs': foreign_refs, 'candidate_refs': owned if candidate else 0,
                          'refs_after_candidate': foreign_refs if candidate else owned+foreign_refs,
                          'asset_row_retained': True, 'own_subtitle_row_retained': subtitle == task,
                          'projected_min_retain_until': projected if candidate else None}
        return key

    def native(name, task=main, category='raw'):
        return f'v2/{category}/{task}/{name}'

    def legacy(name, category='work', task=main):
        return f'{category}/{task}/{name}'

    ordinary = media(native('intermediate.wav'), 'native_owned', owned=5)
    media(native('shared-ref.wav'), 'native_owned', owned=2, foreign_refs=4, hold=f"'{LATER}'",
          retain=f"'{KEEP}'", projected=LATER)
    media(native('retained.wav'), 'native_owned', retain=f"'{KEEP}'", hold=DUE, projected=KEEP)
    media(native('hold-infinity.wav'), 'native_owned', hold="'infinity'", projected='infinity')
    for kind in ('video_final', 'video_dubbed', 'dubbing_audio', 'publish_result'):
        media(native(kind+'.bin'), 'protected_asset_kind', kind=kind)
    media(native('raw-with-final.mp4'), 'native_owned', kind='video_raw')
    media(native('protected-alias.wav'), 'protected_asset_kind')
    asset(native('protected-alias.wav'), kind='publish_result')
    key = media(native('cross-task-asset.wav'), 'cross_task_business_row')
    asset(key, task=other)
    media(native('foreign-subtitles.srt'), 'cross_task_business_row', kind='subtitle_srt', subtitle=other)
    media(native('own-subtitles.srt'), 'native_owned', kind='subtitle_srt', subtitle=main)
    media(native('missing-object.wav'), 'not_registered_live', owned=0, registered=False)
    media(native('deleting.wav'), 'not_registered_live', state='deleting', owned=0)
    media(native('deleted.wav'), 'not_registered_live', state='deleted', owned=0)
    media(native('leased.wav'), 'object_lease_active', lease=f"{AS_OF}+interval '1 second'")
    media(native('lease-equality.wav'), 'native_owned', lease=AS_OF)
    media(native('foreign-ref-only.wav'), 'no_owned_reference', owned=0, foreign_refs=1)
    media(native('not-an-asset.wav'), None, asset_present=False)
    media(native('subtitle-without-asset.srt'), None, asset_present=False, subtitle=main)
    media(native('wrong-task.wav', other), 'native_namespace_unqualified')
    media(native('unknown-category.wav', category='unknown'), 'native_namespace_unqualified')
    media(native('../bad.wav'), 'unsupported_key')
    media(native('a//bad.wav'), 'unsupported_key')
    media(native('non-ascii-字.wav'), 'unsupported_key')
    media(legacy(f'audio_{SHA[:16]}_0123456789ab.wav'), 'legacy_ledger_owned')
    media(legacy(f'audio_{SHA[:16]}_0123456789ac.wav'), 'legacy_provenance_unqualified', registry_size=21)
    media(legacy(f'audio_{SHA[:16]}_0123456789ad.wav'), 'legacy_provenance_unqualified', registry_sha='b'*64)
    media(legacy('audio_0000000000000000_0123456789ab.wav'), 'legacy_provenance_unqualified')
    media(legacy(f'audio_{SHA[:16]}_0123456789ae.wav'), 'legacy_provenance_unqualified', kind='log')
    media(legacy(f'audio_{SHA[:16]}_0123456789ab.wav', task=other), 'legacy_provenance_unqualified')
    media(legacy('audio.wav'), 'legacy_provenance_unqualified')
    media(legacy(f'audio_{SHA[:16]}_0123456789af.wav'), 'not_registered_live', owned=0, registered=False)
    media(legacy(f'video_{SHA[:16]}_0123456789ab.mp4', 'raw'), 'legacy_ledger_owned', kind='video_raw')
    media(legacy(f'metadata_{SHA[:16]}_0123456789ab.json', 'raw'), 'legacy_ledger_owned', kind='metadata_json')
    media(legacy(f'subtitle_zh_{SHA[:16]}_0123456789ab.srt', 'sub'), 'legacy_ledger_owned', kind='subtitle_srt')
    media(legacy(f'subtitle_zh_{SHA[:16]}_0123456789ab.ass', 'sub'), 'legacy_ledger_owned', kind='subtitle_ass')
    media(legacy(f'subtitle_segments_{SHA[:16]}_0123456789ab.json', 'sub'), 'legacy_ledger_owned', kind='segments_json')
    media(legacy(f'cover_youtube_{SHA[:16]}_0123456789ab.jpg', 'final'), 'legacy_ledger_owned', kind='cover_image')

    low = media(native('lower-uuid.mp4', no_final), 'native_owned', kind='video_raw', task=no_final,
                identity={'id_sql': f"'{uid(500)}'"})
    high = media(native('higher-uuid.mp4', no_final), 'last_raw_without_final', kind='video_raw', task=no_final,
                 identity={'id_sql': f"'{uid(501)}'"})
    wait_key = media(native('wait.wav', gated), 'native_owned', task=gated)
    ack_key = media(native('acked.wav', acked), 'native_owned', task=acked)
    for task, count in [(cap, 1000), (too_many, 1001)]:
        seeds.append(f"""INSERT INTO assets(id,task_id,kind,storage_key)
          SELECT gen_random_uuid(),'{task}','log','v2/raw/{task}/large-'||n FROM generate_series(1,{count}) n;""")
    seeds.append(f"""INSERT INTO storage_workdirs(path_key,task_id,workflow_id,state,due_at,lease_until) VALUES
       ('v2/raw/{main}','{main}','{old}','retained','{KEEP}',NULL),
       ('v2/sub/{main}','{main}','{old}','deleting',{DUE},NULL),
       ('v2/render/{main}','{main}','{foreign}','retained',{DUE},NULL),
       ('work/{main}','{main}','{newest}','retained',{DUE},NULL),
       ('v2/raw/{dirs_only}','{dirs_only}','{dirs_flow}','retained',{DUE},{AS_OF}+interval '1 second'),
       ('v2/sub/{dirs_only}','{dirs_only}','{dirs_flow}','deleted',{DUE},NULL),
       ('v2/render/{dirs_only}','{other}','{foreign}','retained',{DUE},NULL),
       ('v2/dubbing/{dirs_only}','{dirs_only}','{dirs_flow}','retained',{DUE},{AS_OF});""")
    # Send seeds in small transactions; this SQL never runs on a nonfixture database.
    for i in range(0, len(seeds), 50):
        f.sql('BEGIN;' + ''.join(seeds[i:i+50]) + 'COMMIT;')

    sentinel = f.root / ordinary
    sentinel.parent.mkdir(parents=True)
    sentinel.write_bytes(b'synthetic stored intermediate')
    old_sentinel = f.root / 'work' / main / 'fixture-sentinel'
    old_sentinel.parent.mkdir(parents=True)
    old_sentinel.write_bytes(b'synthetic legacy directory sentinel')

    def fingerprints():
        return [(p.stat().st_ino, p.stat().st_mtime_ns, p.read_bytes()) for p in (sentinel, old_sentinel)]

    before = snapshot(f), fingerprints()
    event = (BASE/'publish_cleanup_event_audit.sql').read_text(encoding='utf-8').strip().removesuffix(';')
    storage = (BASE/'publish_cleanup_storage_audit.sql').read_text(encoding='utf-8')
    events = (e_main, e_raw, e_wait, e_limit, e_ack, uid(499), e_cap, e_dirs)
    requests = '\n'.join(f"EXECUTE audit_cleanup_storage('{e}',{AS_OF});" for e in events)
    rows = f.sql(f"""BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
       SET LOCAL lock_timeout='250ms'; SET LOCAL statement_timeout='3s'; SET LOCAL TIME ZONE 'UTC';
       SELECT current_setting('transaction_isolation'),current_setting('transaction_read_only');
       PREPARE audit_cleanup_storage(uuid,timestamptz) AS WITH event_audit AS MATERIALIZED ({event}), {storage}
       {requests}
       SELECT pg_current_xact_id_if_assigned() IS NULL; ROLLBACK;""").splitlines()
    assert rows[0] == 'repeatable read|on' and rows[-1] == 't', rows
    results = [json.loads(row) for row in rows[1:-1]]
    for result in results:
        assert result['read_only'] is True and result['deletion_authorized'] is False
    regular, raw, wait, limit, ack, missing, boundary, workdirs_only = results
    assert regular['event']['decision'] == raw['event']['decision'] == 'review_storage'
    assert regular['storage_status'] == raw['storage_status'] == 'snapshot_only'
    assert {x['storage_key']: x for x in raw['objects']} == {k: check.pop(k) for k in (low, high)}
    assert not raw['workdirs']
    check.pop(wait_key)
    check.pop(ack_key)
    actual = {x['storage_key']: x for x in regular['objects']}
    assert len(actual) == len(regular['objects'])
    assert actual == check, {k: (check.get(k), actual.get(k)) for k in check.keys() | actual.keys() if check.get(k) != actual.get(k)}
    by_category = {x['path_key'].split('/')[1]: x for x in regular['workdirs']}
    assert len(regular['workdirs']) == 4
    for category, decision, flow, due in [('raw', 'extension_candidate', old, KEEP),
            ('sub', 'hold_workdir_state', old, None), ('render', 'hold_foreign_workdir', foreign, None),
            ('dubbing', 'registration_candidate', newest, HOUR)]:
        assert by_category[category] == {'path_key': f'v2/{category}/{main}', 'decision': decision,
                                         'workflow_id': flow, 'projected_due_at': due}
    for result, event_decision, storage_status in [(wait, 'wait', 'event_ineligible'),
            (limit, 'review_storage', 'asset_key_limit'), (ack, 'would_ack', 'event_ineligible'),
            (missing, 'ignore', 'event_ineligible')]:
        assert result['event']['decision'] == event_decision and result['storage_status'] == storage_status, result
        assert not result['objects'] and not result['workdirs'], result
    assert boundary['storage_status'] == 'snapshot_only' and not boundary['workdirs']
    at_cap = boundary['objects']
    assert len(at_cap) == 1000 and {x['storage_key'] for x in at_cap} == {native(f'large-{n}', cap) for n in range(1, 1001)}
    assert all(x['decision'] == 'hold' and x['reason'] == 'not_registered_live' for x in at_cap)
    assert workdirs_only['storage_status'] == 'snapshot_only' and not workdirs_only['objects']
    assert workdirs_only['workdirs'] == [
        {'path_key': f'v2/{category}/{dirs_only}', 'decision': decision, 'workflow_id': flow, 'projected_due_at': due}
        for category, decision, flow, due in [('dubbing', 'extension_candidate', dirs_flow, HOUR),
            ('raw', 'hold_workdir_state', dirs_flow, None), ('render', 'hold_foreign_workdir', foreign, None),
            ('sub', 'hold_workdir_state', dirs_flow, None)]]
    assert before == (snapshot(f), fingerprints())
    print(f'PASS storage audit: {len(actual)+2} classified keys + 1000 at cap, eight workdirs, eight events; rows and sentinels unchanged')


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    env = {'PATH': PATH, 'LC_ALL': 'C'}
    if len(sys.argv) == 1:
        os.execvpe('unshare', ['unshare', '-mn', '--propagation', 'private', '--', sys.executable,
                   '-B', str(Path(__file__).resolve()), os.readlink('/proc/self/ns/net'),
                   os.readlink('/proc/self/ns/mnt')], env)
    assert len(sys.argv) == 3 and os.readlink('/proc/self/ns/mnt') != sys.argv[2]
    namespace_check(env, sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='vr-publish-storage-audit-', dir='/tmp') as tmp:
        f = Fixture(Path(tmp), env)
        try:
            f.init()
            verify(f)
        except subprocess.CalledProcessError as err:
            raise RuntimeError(f'fixture command failed ({err.returncode}): {err.stderr}') from None
        finally:
            f.close()


if __name__ == '__main__':
    main()
