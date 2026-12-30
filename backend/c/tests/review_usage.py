"""Publish review reads and AI billing, only synthetic records."""
from uuid import UUID

from paired_behavior import paired

TASK, OTHER = str(UUID(int=1)), str(UUID(int=2))
REVIEW = '/api/v1/settings/review'
RESULT = '/api/v1/tasks/'+TASK+'/publish_review'
USAGE = '/api/v1/operations/ai-usage'
PRICE = USAGE+'/pricing'
EXTRA = '''SELECT jsonb_build_array((SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
                                   (SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM ai_usage_events a))'''
SEED = f"""
INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
VALUES('{TASK}','local','own','ready_for_review','rust');
INSERT INTO ai_usage_events(id,task_id,provider,model,operation,success,status_code,input_tokens,
  output_tokens,total_tokens,latency_ms,estimated_cost_microusd,created_at) VALUES
(gen_random_uuid(),'{TASK}','P','m','fixture',true,200,100,50,150,1,NULL,now()-interval '10 minutes'),
(gen_random_uuid(),NULL,'Q','m','fixture',false,429,10,0,10,4,200000,now()-interval '2 hours'),
(gen_random_uuid(),NULL,'R','x','fixture',true,200,1,2,3,4,NULL,now()-interval '2 days');
"""

with paired(seed=SEED, extra=EXTRA) as p:
    for path in [REVIEW, RESULT, USAGE, PRICE]:
        p.check(path, auth=False, status=401)
    assert p.check(REVIEW)['enabled']
    assert p.check(RESULT)['enabled']
    p.check(RESULT.replace(TASK, OTHER), status=404)
    p.check(RESULT.replace(TASK, 'bad'), status=400)
    for side in p.sides:
        side.sql('''INSERT INTO app_settings(key,value_json,version) VALUES('publish.review.settings',
          '{"enabled":false,"blocked_words":" Cat，cat；甲, 乙 ","ai_rules":" 规则 "}',1);
          UPDATE tasks SET publish_review_result='{"approved":true}',publish_review_approved=true,
          publish_review_checked_at='2026-01-01T00:00:00Z',publish_review_fingerprint='stale',
          publish_meta_json='{"title":"sample"}' ''')
    p.last = p.state()
    assert p.check(REVIEW) == dict(enabled=False, blocked_words=['Cat', '甲', '乙'], ai_rules='规则')
    assert p.check(RESULT)['enabled'] is False
    p.check(PRICE)
    p.check(PRICE, {}, auth=False, method='PUT', status=401)
    assert p.check(USAGE)['requests'] == 2
    prices = {'models': {' P:m ': {'input_per_million_usd': '2.5', 'output_per_million_usd': 3},
                         'm': {'input_per_million_usd': 10}}}
    assert p.check(PRICE, prices, method='PUT', mutate=True) == p.check(PRICE)
    summary = p.check(USAGE+'?hours=1&recent_limit=1')
    assert summary['requests'] == 1 and summary['estimated_cost_usd'] == 0.0004
    total = p.check(USAGE+'?hours=2160&recent_limit=200')
    assert total['requests'] == 3 and total['failures'] == 1 and total['priced_requests'] == 2
    assert total['estimated_cost_usd'] == 0.2004
    assert p.check(PRICE, {'models': {}}, method='PUT', mutate=True) == p.check(PRICE)
    assert p.last['settings']['ai.usage.pricing'][1] == 2
    p.check(PRICE, {'models': []}, method='PUT', status=400)
    for query in ('hours=0', 'hours=2161', 'recent_limit=0', 'recent_limit=201'):
        p.check(USAGE+'?'+query, status=400)
