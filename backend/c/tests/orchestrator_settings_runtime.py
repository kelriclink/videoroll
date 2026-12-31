"""Production API round trips against isolated cloned PostgreSQL databases."""
from paired_behavior import paired


with paired() as p:
    storage = '/api/v1/settings/storage'
    assert p.check(storage) == {'asset_ttl_days': 0}
    assert p.check(storage + '?include_capabilities=false') == {'asset_ttl_days': 0}
    capability = p.check(storage + '?ignored=' + 'x' * 64 + '&include_capabilities=true')
    assert capability['capabilities'] == {
        'native_published_retention_enabled': False,
        'terminal_cleanup_enabled': False,
        'legacy_scheduled_cleanup_configured': False,
        'failed_retention_hours': 48,
        'manual_cleanup_batch_limit': 32,
    }
    for query in ('include_capabilities', 'include_capabilities=1',
                  'include_capabilities=' + 'x' * 64,
                  'include_capabilities=false&include_capabilities=true'):
        p.check(storage + '?' + query, status=400)

    pricing = '/api/v1/operations/ai-usage/pricing'
    rates = {'models': {str(i): {'input_per_million_usd': n, 'output_per_million_usd': 0}
                        for i, n in enumerate([0.1, 0.05, 0.15, 100, 1e16, 0.1234567890123456])}}
    assert p.check(pricing, rates, method='PUT', mutate=True) == rates
    assert p.check(pricing) == rates
    for side in p.sides:
        side.sql("""UPDATE app_settings
            SET value_json='{"models":{"old-C":{"input_per_million_usd":0.10000000000000001}}}'
            WHERE key='ai.usage.pricing'""")
    p.last = p.state()
    assert p.check(pricing)['models']['old-C']['input_per_million_usd'] == 0.1
