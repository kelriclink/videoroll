#!/usr/bin/env python3
"""Actual Rust/default C GET preflight, disposable PG and no provider I/O."""
import json
import pathlib
import socket
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import quote
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_dictionary_promote_no_key_differential as locks

P="/api/v1/subtitle/translate/model-providers/"
def call(port,id="target"):
    return read.call(port,P+quote(id,safe="")+"/remote-models",read.API)
def save(expression):
    fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.model_providers',"+
                expression+",7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7")
def j(v):return fixture.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"
def snapshot():
    # Fingerprint the entire fixture row including update timestamp without
    # exporting raw values (even though all credentials here are synthetic).
    return fixture.sql("SELECT md5(to_jsonb(a)::text) FROM app_settings a WHERE key='subtitle.model_providers'")
def literal_provider(base):
    return {"id":"target","base_url":base,"api_key_enc":"synthetic-never-read"}

def main():
    instances=[]
    try:
        locks.write.gate="false"
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-remote-preflight-") as tmp:
            root=pathlib.Path(tmp)
            for name,binary in (("rust",fixture.RUST),("c",fixture.C)):
                home=root/name;home.mkdir();instances.append(fixture.start(binary,home,db))
            r,c=(x[2] for x in instances)
            services=[]
            for binary,home in ((fixture.RUST,root/"rust"),(fixture.C,root/"c")):
                service=read.service(binary,home,db);services.append(service);instances.append(service)
            rs,cs=(x[2] for x in services)
            def service_call(port,id="target",headers=read.HEADER,method="GET",query=""):
                return read.call(port,P.removeprefix("/api/v1")+quote(id,safe="")+"/remote-models"+query,
                                 headers,method=method)
            data=[
                ({},400),({"providers":None},400),({"providers":"wrong"},400),
                ({"providers":[None,3,{"id":1},{"id":"other"}]},400),
                ({"providers":[{"id":"target","base_url":None},literal_provider("http://169.254.169.254")]},400),
                ({"providers":[literal_provider(""),literal_provider("http://169.254.169.254")]},400),
                ({"providers":[literal_provider("x"*2049)]},400),
                ({"providers":[literal_provider("http://127.0.0.1:1/"+("x"*(2048-len("http://127.0.0.1:1/"))))]},400),
                ({"providers":[literal_provider("http://169.254.169.254")]},400),
                ({"providers":[literal_provider("https://169.254.169.254/v1")]},400),
                ({"providers":[literal_provider("http://127.0.0.1:1")]},400),
                ({"providers":[literal_provider("https://user:pass@127.0.0.1/v1")]},400),
                ({"providers":[literal_provider("https://127.0.0.1/v1?query=x")]},400),
                ({"providers":[literal_provider("https://127.0.0.1/v1#x")]},400),
                ({"providers":[{"id":str(i)} for i in range(201)]},400),
            ]
            def pair(expected,id="target"):
                before=snapshot();a=call(r,id);b=call(c,id)
                ar,ac=service_call(rs,id),service_call(cs,id)
                assert a==b==ar==ac and a[0]==expected,(id,a,b,ar,ac,expected)
                assert before==snapshot()
            fixture.sql("DELETE FROM app_settings WHERE key='subtitle.model_providers'");pair(400)
            for body,expected in data:
                save(j(body));pair(expected)
            # JSONB already materializes duplicates as last-wins; it is
            # whole Value deserialization that must precede target selection.
            save("""'{"providers":[{"id":"target","base_url":null,"base_url":""}]}'::jsonb""");pair(400)
            save("""'{"providers":null,"providers":[{"id":"target","base_url":""}]}'::jsonb""");pair(400)
            for n,expected in ((125,400),(126,400),(127,500),(150,500)):
                save("jsonb_build_object('ignored',(repeat('[',"+str(n)+")||'0'||repeat(']',"+str(n)+"))::jsonb)")
                pair(expected)
            for n in ("1e309","-1e309"):
                save("jsonb_build_object('ignored',"+n+"::numeric,'providers','[]'::jsonb)")
                pair(500)
            # Malformed unrelated JSONB wins over the provider-count limit
            # because Rust first materializes the entire stored Value.
            save("jsonb_build_object('ignored',1e309::numeric,'providers',"+
                 "(SELECT jsonb_agg(i) FROM generate_series(1,201) AS i))")
            pair(500)
            # Numeric extremes that are potentially rounding-sensitive and
            # byte budget are deliberate C-specific safety holds.
            for expr in ("jsonb_build_object('ignored',1.1e308::numeric)",
                         "jsonb_build_object('ignored',repeat('x',2097152))"):
                save(expr);before=snapshot()
                a,b=call(r),call(c)
                ar,ac=service_call(rs),service_call(cs)
                assert a==ar and a[0]==400 and b==ac==(503,{"detail":"remote model provider catalog exceeds qualified bounds"}),(a,b,ar,ac)
                assert before==snapshot()
            save(j({"providers":[literal_provider("https://example.test/v1")]}))
            before=snapshot()
            public_hold=(501,{"detail":"remote model public HTTPS transport not migrated"})
            assert call(c)==public_hold and service_call(cs)==public_hold
            assert read.call(c,P+"target/remote-models",{})[0]==401
            assert before==snapshot()
            # Every original standalone request below uses an invalid empty
            # URL or missing ID so it cannot reach DNS, transport or key decode.
            save(j({"providers":[literal_provider(""),{"id":"A"*128,"base_url":""},
                                 {"id":"a-b_C1","base_url":""},{"id":"punct!","base_url":""}]}))
            before=snapshot()
            invalid_url=(400,{"detail":"invalid input: remote provider URL invalid"})
            not_found=(404,{"detail":"Not Found"})
            missing=(400,{"detail":"invalid input: save the provider before fetching remote models"})
            for id in ("target","A"*128,"a-b_C1"):
                assert service_call(rs,id)==service_call(cs,id)==invalid_url
            assert service_call(rs,"A"*129)==service_call(cs,"A"*129)==(400,{"detail":"invalid input: remote provider ID invalid"})
            assert service_call(rs,"missing")==service_call(cs,"missing")==missing
            assert service_call(rs,query="?literal=1")==service_call(cs,query="?literal=1")==invalid_url
            for header,want in (({},(401,{"detail":"internal service credentials required"})),
                    (read.API,(401,{"detail":"internal service credentials required"})),
                    ({"x-videoroll-internal-token":"v1.invalid"},(403,{"detail":"invalid internal service credentials"}))):
                assert service_call(rs,headers=header)==service_call(cs,headers=header)==want
            for verb in ("POST","PUT","DELETE"):
                assert service_call(rs,method=verb)==service_call(cs,method=verb)==not_found
            for port in (rs,cs):
                assert read.call(port,P+"target/remote-models",read.HEADER)==not_found
            # Wrong standalone role must not gain the new route.
            for binary in (fixture.RUST,fixture.C):
                home=root/(binary.name+"-wrong-role");home.mkdir()
                other=read.service(binary,home,db,role="youtube-ingest");instances.append(other)
                assert service_call(other[2])==not_found
                fixture.stop(other);instances.remove(other)
            # Path<String> is broader for Rust standalone. C deliberately
            # admits only ASCII-safe decoded IDs. Known alias mismatches are
            # read-only observations, not raw ingress equivalence.
            assert service_call(rs,"punct!")==invalid_url and service_call(cs,"punct!")==not_found
            for id in ("中文","x/y"):
                assert service_call(rs,id)==missing and service_call(cs,id)==not_found
            alias="/subtitle/%74ranslate/model-providers/target/remote-models"
            assert read.call(rs,alias,read.HEADER)==not_found
            assert read.call(cs,alias,read.HEADER)==invalid_url
            assert before==snapshot()
            for instance in reversed(services):fixture.stop(instance);instances.remove(instance)
            # Shared DB lane has a bounded try-lock and separate statement
            # timeout, so two blocked requests must not starve the reactor.
            with locks.holder("LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE") as holder:
                with ThreadPoolExecutor(max_workers=2) as pool:
                    first=pool.submit(call,c)
                    locks.wait(lambda:locks.lock_waiting("WITH raw AS MATERIALIZED"))
                    second=pool.submit(call,c)
                    time.sleep(.15)
                    start=time.monotonic()
                    assert read.call(c,"/health",{})[0]==200 and time.monotonic()-start<1
                    assert call(c)[0]==503
                    assert first.result(timeout=7)[0] in (500,503)
                    assert second.result(timeout=7)[0] in (500,503)
                locks.commit(holder)
            assert call(c)[0]==400 and before==snapshot()
            # A canceled admitted request releases its lane after the
            # bounded libpq query finishes; next request recovers.
            with locks.holder("LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE") as holder:
                with socket.create_connection(("127.0.0.1",c),timeout=2) as sock:
                    raw=f"GET {P}target/remote-models HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                    for k,v in read.API.items():raw+=f"{k}: {v}\r\n"
                    sock.sendall((raw+"\r\n").encode())
                    locks.wait(lambda:locks.lock_waiting("WITH raw AS MATERIALIZED"))
                time.sleep(.25);locks.commit(holder)
            locks.wait(lambda:not locks.lock_waiting("WITH raw AS MATERIALIZED"))
            assert call(c)[0]==400 and before==snapshot()
            print("PASS 25 actual Rust/C typed JSONB pairs in browser + HMAC, C safety holds, public no-wire, HMAC auth/roles/method/known raw mismatch, bounded lane and cancellation recovery",flush=True)
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
