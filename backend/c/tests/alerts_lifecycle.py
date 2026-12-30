"""Operator alerts: synthetic scanner, deduplication and transitions."""
from datetime import datetime
from uuid import UUID

from paired_behavior import paired

BASE = '/api/v1/operations/alerts'
TASK, FLOW, JOB, ALERT, ABSENT = [str(UUID(int=i)) for i in range(1, 6)]
SEED = f"""
INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
VALUES('{TASK}','local','own','failed','rust');
INSERT INTO vr2_workflows(id,task_id,generation) VALUES('{FLOW}','{TASK}',1);
INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state,last_error)
VALUES('{JOB}','{FLOW}','{TASK}','download',1,'probe','failed','synthetic');
INSERT INTO alert_events(id,fingerprint,source,severity,title,message,details_json)
VALUES('{ALERT}','probe','manual','warning','seed','','{{}}');
"""
EXTRA = 'SELECT jsonb_agg(to_jsonb(a) ORDER BY fingerprint) FROM alert_events a'


def normalize(x):
    if isinstance(x, list):
        return list(map(normalize, x))
    if not isinstance(x, dict):
        return x
    row = {}
    for k, v in x.items():
        if k.endswith('_at') and v is not None:
            assert datetime.fromisoformat(v).tzinfo is not None
            row[k] = 'timestamp'
        elif k == 'id' and x['fingerprint'] != 'probe':
            assert UUID(v).int
            row[k] = x['fingerprint']
        elif k in ('details', 'details_json'):
            row[k] = v
        else:
            row[k] = normalize(v)
    return row


with paired(seed=SEED, seeded_jobs=1, extra=EXTRA, normalize=normalize) as p:
    def post(route, body=None, status=200, auth=True):
        return p.check(BASE+'/'+route, body, method='POST', auth=auth, status=status, mutate=status == 200)

    report = dict(fingerprint='probe', source='manual', title='提示', details={'task_id': TASK})
    p.check(BASE, auth=False, status=401)
    for route in ['report', 'scan', ALERT+'/ack', ALERT+'/resolve']:
        post(route, report if route == 'report' else None, 401, False)
    for action in ['ack', 'resolve']:
        post(ABSENT+'/'+action, status=404)
    for query in ['status=no', 'limit=0', 'limit=1001']:
        p.check(BASE+'?'+query, status=400)
    for bad in [dict(details=[]), dict(severity='high'), dict(title='字'*256), dict(fingerprint='')]:
        post('report', report | bad, 400)
    assert post('report', report | dict(fingerprint='missing', resolved=True)) is None
    assert post('report', report | dict(title='字'*255))['occurrence_count'] == 2
    assert post(ALERT+'/ack')['status'] == 'acknowledged'
    duplicate = post('report', report | dict(severity='critical'))
    assert duplicate['id'] == ALERT and duplicate['occurrence_count'] == 3 and duplicate['status'] == 'acknowledged'
    assert p.check(BASE+'?status=active&task_id='+TASK) == [duplicate]
    assert post(ALERT+'/resolve')['status'] == 'resolved'
    assert p.check(BASE+'?status=active') == []
    reopened = post('report', report)
    assert reopened['status'] == 'open' and reopened['resolved_at'] is reopened['acknowledged_at'] is None
    assert post('report', report | dict(resolved=True))['status'] == 'resolved'
    scan = post('scan')
    assert scan['active'] == 1 and scan['alerts'][0]['severity'] == 'warning'
    ids = [s.sql("SELECT id FROM alert_events WHERE source='v2_job'") for s in p.sides]
    assert post('scan')['alerts'][0]['occurrence_count'] == 1
    assert p.check(BASE+'?limit=1') == scan['alerts']
    for side, uid in zip(p.sides, ids):
        assert side.sql("SELECT id FROM alert_events WHERE source='v2_job'") == uid
        side.sql("UPDATE vr2_jobs SET state='unknown'")
    assert post('scan')['alerts'][0]['severity'] == 'critical'
    for side in p.sides:
        side.sql("UPDATE vr2_jobs SET state='succeeded'")
    assert post('scan')['resolved'] == 1 and post('scan')['resolved'] == 0
    assert len(p.check(BASE+'?status=resolved&limit=1000')) == 2
