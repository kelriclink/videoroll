"""V1 settings PUT/GET and error parity."""
from concurrent.futures import ThreadPoolExecutor
import select
import subprocess
import time

from paired_behavior import paired


def lock_probe(pair, path):
    # Hold the same advisory key, then commit a concurrent change before the PUT can read it.
    results = []
    for side in pair.sides:
        f = side.f
        cmd = f.docker('exec', '-i', f.container, 'psql', '-U', 'postgres', '-d', side.name,
                       '-Atq', '-v', 'ON_ERROR_STOP=1')
        with ThreadPoolExecutor(1) as pool, subprocess.Popen(
                cmd, env=f.env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as sql:
            sql.stdin.write("BEGIN; SELECT 'locked' FROM pg_advisory_xact_lock(hashtextextended('vr2.youtube.settings',0));\n")
            sql.stdin.flush()
            assert select.select([sql.stdout], [], [], 5)[0] and sql.stdout.readline().strip() == 'locked'
            put = pool.submit(side.http, path, {'home_scan_enabled': True}, True, 'PUT')
            deadline = time.monotonic()+5
            while side.sql("SELECT count(*) FROM pg_locks WHERE locktype='advisory' AND NOT granted AND database=(SELECT oid FROM pg_database WHERE datname=current_database())") != '1':
                assert not put.done() and time.monotonic() < deadline
            sql.communicate("""UPDATE app_settings SET value_json=value_json || '{"home_scan_limit":27}'::jsonb,
                            version=version+1 WHERE key='youtube.settings'; COMMIT;""", timeout=5)
            assert sql.returncode == 0
            results.append(put.result())
    response = pair.compare(results)
    assert response[0] == 200 and response[2]['home_scan_limit'] == 27 and response[2]['home_scan_enabled']
    pair.last = pair.state()
    assert pair.last['settings']['youtube.settings'][1] == 3
    pair.count += 1
    assert pair.check(path) == response[2]


with paired(settings=True) as p:
    for path, field, good, bad in [
        ('/api/v1/settings/storage', 'asset_ttl_days', 24, 'bad'),
        ('/api/v1/settings/youtube', 'home_scan_limit', 23, 'bad'),
        ('/api/v1/subtitle/translate/settings', 'default_batch_size', 12, 'bad'),
        ('/subtitle/translate/settings', 'default_batch_size', 17, 'bad'),
    ]:
        p.check(path, auth=False, status=401)
        p.check(path)
        p.check(path, {field: good}, method='PUT', auth=False, status=401)
        p.check(path, {field: bad}, method='PUT', status=400)
        result = p.check(path, {field: good}, method='PUT', mutate=True)
        assert result[field] == good and p.check(path) == result
        if field == 'default_batch_size':
            assert p.check(path, {field: 50}, method='PUT', mutate=True)[field] == 50
    path = '/api/v1/settings/dubbing'
    p.check(path, auth=False, status=401)
    p.check(path)
    for sub, key in [('batch', 'tts'), ('moss-batch', 'moss')]:
        p.check(path+'/'+sub, {key+'_auto_batch': True, key+'_batch_size': 1}, method='PUT', auth=False, status=401)
        for size in [0, 32]:
            body = {key+'_auto_batch': False, key+'_batch_size': size}
            result = p.check(path+'/'+sub, body, method='PUT', status=200 if size else 400, mutate=bool(size))
        assert p.check(path)['native'] == result and result[key+'_batch_size'] == 32
    provider = path+'/provider'
    p.check(provider, {'provider': 'invalid'}, method='PUT', status=400)
    p.check(provider, {'provider': 'voxcpm2'}, method='PUT', status=401, auth=False)
    assert p.check(provider, {'provider': 'voxcpm2'}, method='PUT') == p.check(path)['native']
    p.check(provider, {'provider': 'moss-tts'}, method='PUT', status=409)

    path = '/api/v1/settings/storage'
    for days, want in [(-1, 0), (3651, 3650)]:
        assert p.check(path, {'asset_ttl_days': days, 'expected_version': 0}, method='PUT',
                       mutate=True)['asset_ttl_days'] == want
    assert p.last['settings']['storage.retention'][1] == 3
    p.check(path, {'asset_ttl_days': None}, method='PUT')
    assert p.last['settings']['subtitle.translate'][1] == 1
    path = '/api/v1/settings/youtube'
    p.check(path, {'expected_version': 0}, method='PUT', status=400)
    p.check(path, {str(i): True for i in range(13)}, method='PUT', status=400)
    lock_probe(p, path)
