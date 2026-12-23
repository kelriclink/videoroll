#!/usr/bin/env python3
"""Actual Rust/C public discovery with fixed original loopback mock gate and disposable PG18.
No real Bilibili traffic, credential, posting, or creator-account operation.
"""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit,parse_qs
import hashlib,json,socket,subprocess,tempfile,threading,time

import source_recovery_differential as f
from http_read_contract_differential import AUTH,compare,exact,json_response,request

PATH="/api/v1/bilibili/discovery"
ORIGIN="http://127.0.0.1:18196"
KEY="bilibili.activity_catalog.v2."+hashlib.sha256(ORIGIN.encode()).hexdigest()
NOTE="公开活动列表仅供浏览，不代表账号有报名或投稿资格。"
NOW=int(time.time())
RANK={"code":0,"data":{"list":[
  {"bvid":" BV1234567890 ","title":" 测试排行 ","tname":" 科技 ","owner":{"name":" 作者 "},"pic":"//i0.hdslb.com/pic.jpg","stat":{"view":" 123 ","like":2.9,"danmaku":-2}},
  {"bvid":"BV1234567890","title":"duplicate"},
  {"bvid":"BVabcdefghij","title":"Second","pic":"https://evil.test/pic","stat":{"view":12.8}},
  {"bvid":"bad","title":"Invalid"},
  {"bvid":"BVzzzzzzzzzz","title":" "},
]}}
def row(i,**extra):
    x={"id":i,"subject_id":int(i)+100,"name":" 活动 "+str(i)+" ","desc":" 公开描述 ",
       "stime":NOW-600,"etime":NOW+7200,"state":1,"pc_url":"https://www.bilibili.com/blackboard/a",
       "pc_cover":"//i0.hdslb.com/cover","mission_id":987,"eligibility":"eligible"}
    x.update(extra);return x
PAGES={
 "1":{"code":0,"data":{"list":[row(101),row("102",state="1",pc_url="https://evil.test/blackboard/x"),row(103,etime=NOW-1),row(101),row(999,state=0)]}},
 "2":{"code":0,"data":{"list":[row(104,pc_url="https://member.bilibili.com/blackboard/b",pc_cover="https://evil.test/x"),row(105,name="x"*101)]}},
}

class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        url=urlsplit(self.path);q=parse_qs(url.query)
        with self.server.lock:
            self.server.calls.append((url.path,q,self.headers.get("Cookie"),self.headers.get("Referer")))
            mode=self.server.mode;delay=self.server.delay
        time.sleep(delay)
        status=200;payload={}
        if url.path=="/x/web-interface/ranking/v2":
            assert q=={"rid":["0"],"type":["all"]};payload=RANK
            if mode in ("fallback","fail"):status=502
        elif url.path=="/x/web-interface/popular":
            assert q=={"pn":["1"],"ps":["20"]};payload=RANK
            if mode=="fail":status=502
        elif url.path=="/x/activity/page/list":
            assert q["plat"]==["1,3"] and q["ps"]==["20"]
            page=q["pn"][0];payload=PAGES.get(page,{"code":0,"data":{"list":[]}})
            if mode in ("repeat","many"):
                offset=0 if mode=="repeat" else (int(page)-1)*20
                payload={"code":0,"data":{"list":[row(2000+offset+i) for i in range(20)]}}
            if mode=="fail" or (mode=="partial" and page=="2"):status=502
        else:status=404
        body=json.dumps(payload,ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Length",str(len(body)));self.end_headers()
        try:self.wfile.write(body)
        except OSError:pass
    def log_message(self,*_):pass

def cache():
    value=f.sql(f"SELECT jsonb_build_object('version',version,'value',value_json)::text FROM app_settings WHERE key='{KEY}'")
    return json.loads(value) if value else None
def clear():f.sql(f"DELETE FROM app_settings WHERE key='{KEY}'")
def age(seconds):f.sql(f"UPDATE app_settings SET value_json=jsonb_set(value_json,'{{fetched_at}}',to_jsonb(extract(epoch FROM now())::bigint-{seconds})) WHERE key='{KEY}'")
def get(port,url=PATH):
    response=request(port,url,AUTH)
    assert response.status==200,response
    return response.body
def equivalent(r,c):
    for part in ("ranking","activities"):
        a,b=r[part].copy(),c[part].copy()
        ta=a.pop("fetched_at");tb=b.pop("fetched_at")
        assert (ta is None)==(tb is None),(r,c)
        if ta is not None:
            assert abs((datetime.fromisoformat(ta)-datetime.fromisoformat(tb)).total_seconds())<3,(ta,tb)
        assert a==b,(part,a,b)
    assert r["note"]==c["note"]==NOTE

def main():
    # Bind exact original test gate first. Fail closed if any listener exists;
    # never send test traffic to existing service on this port.
    server=ThreadingHTTPServer(("127.0.0.1",18196),Handler)
    server.lock=threading.Lock();server.calls=[];server.mode="healthy";server.delay=0
    worker=threading.Thread(target=server.serve_forever,daemon=True);worker.start()
    old=f.env_for
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-discovery-") as d:
            root=Path(d)
            f.env_for=lambda r,d:dict(old(r,d),VIDEOROLL_V2_TEST_BILI_DISCOVERY_BASE=ORIGIN+"/",
                    VIDEOROLL_V2_ALLOW_TEST_BILI_DISCOVERY_LOOPBACK="true")
            def launch(binary):return f.start(binary,root,db)
            pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                ports=[x[2] for x in pair]
                exact(ports,PATH,json_response(401,{"detail":"not authorized"}))
                assert not server.calls
                for q in ("?refresh=bad","?refresh=true&refresh=false","?refresh"):
                    a,b=compare(ports,PATH+q,AUTH)
                    assert a==b and a.status==400,(q,a,b)
                assert not server.calls
                r=get(ports[0]);raw_r=cache()
                clear()
                c=get(ports[1]);raw_c=cache()
                equivalent(r,c)
                assert r["ranking"]["items"][0]["views"]==123 and r["ranking"]["items"][0]["likes"]==2
                assert [x["id"] for x in r["activities"]["items"]]==[101,104]
                assert all(x["eligibility"]=="unknown" for x in r["activities"]["items"])
                assert len(server.calls)==6 and all(x[2] is None and x[3]=="https://www.bilibili.com/" for x in server.calls)
                for raw in (raw_r,raw_c):
                    assert raw["version"]==1
                    assert [x["id"] for x in raw["value"]["rows"]]==[101,102,104]
                    assert not any("mission_id" in x or "eligibility" in x for x in raw["value"]["rows"])
                a=raw_r["value"].copy();b=raw_c["value"].copy()
                a.pop("fetched_at");b.pop("fetched_at");assert a==b,(a,b)
                before=len(server.calls)
                for p in ports:
                    for q in ("","?refresh=false","?refresh=true"):
                        data=get(p,PATH+q);assert data["activities"]["cache_hit"]
                assert len(server.calls)==before
                assert cache()==raw_c
                # Force refresh starts after 60s, normal GET remains cached
                # until 300s. Repeat with aged DB independently per runtime.
                for p in ports:
                    age(100);saved=cache();before=len(server.calls)
                    assert get(p)["activities"]["cache_hit"] and len(server.calls)==before
                    refreshed=get(p,PATH+"?refresh=true")
                    assert not refreshed["activities"]["cache_hit"] and len(server.calls)==before+2
                    assert cache()["version"]==saved["version"]+1
                assert f.sql("SELECT count(*) FROM app_settings WHERE key <> "+f.literal(KEY))=="0"
                assert f.sql("SELECT count(*) FROM tasks")=="0"
                print("PASS discovery actual ranking/activity projection, query/auth, public cache schema and 60s cooldown",flush=True)
            finally:
                for x in reversed(pair):f.stop(x)
            # Fresh shared DB activity cache after restart; ranking process-local
            # fallback. Compare both independent processes.
            server.mode="fallback";before=len(server.calls);pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                r,c=[get(x[2]) for x in pair];equivalent(r,c)
                assert r["ranking"]["source"]=="热门综合" and r["activities"]["cache_hit"]
                assert len(server.calls)==before+4
            finally:
                for x in reversed(pair):f.stop(x)
            # Stale existing cache on partial failure; do not update version/data.
            age(400);old_cache=cache();server.mode="partial";pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                r,c=[get(x[2]) for x in pair];equivalent(r,c)
                assert r["activities"]["stale"] and r["activities"]["cache_hit"]
                assert r["activities"]["error"]=="上游暂时不可用，显示共享缓存"
                assert cache()==old_cache
            finally:
                for x in reversed(pair):f.stop(x)
            # No old cache, partial page not persisted. Expired stale cache likewise.
            clear();pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                r,c=[get(x[2]) for x in pair];equivalent(r,c)
                assert r["activities"]["error"]=="活动目录部分页面暂不可用"
                assert not r["activities"]["stale"] and cache() is None
            finally:
                for x in reversed(pair):f.stop(x)
            server.mode="fail";pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                r,c=[get(x[2]) for x in pair];equivalent(r,c)
                assert r["ranking"]["items"]==[] and r["activities"]["items"]==[]
                assert cache() is None
            finally:
                for x in reversed(pair):f.stop(x)
            print("PASS fallback, restart shared cache, stale/partial/unavailable boundaries and no partial cache overwrite",flush=True)
            # Repeat signatures terminate even on full pages. Fifty-page
            # upper bound processes exactly 1000 distinct active public rows.
            for mode_name,pages,items in (("repeat",2,20),("many",50,1000)):
                server.mode=mode_name;pair=[];clear()
                try:
                    for binary in (f.RUST,f.C):pair.append(launch(binary))
                    before=len(server.calls)
                    r=get(pair[0][2]);assert len(server.calls)==before+pages+1
                    raw_r=cache();clear()
                    before=len(server.calls)
                    c=get(pair[1][2]);assert len(server.calls)==before+pages+1
                    raw_c=cache()
                    equivalent(r,c)
                    assert len(r["activities"]["items"])==items and r["activities"]["pages"]==pages
                    old_rows=raw_r["value"]["rows"]
                    assert old_rows==raw_c["value"]["rows"] and len(old_rows)==items
                finally:
                    for x in reversed(pair):f.stop(x)
            age(3700);old_cache=cache();server.mode="fail";pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                r,c=[get(x[2]) for x in pair];equivalent(r,c)
                assert r["activities"]["items"]==[] and cache()==old_cache
            finally:
                for x in reversed(pair):f.stop(x)
            print("PASS duplicate full-page detection, 50-page / 1000-row cap and expired old cache boundary",flush=True)
            clear()

            server.mode="healthy";server.delay=.65
            c=launch(f.C)
            try:
                before=len(server.calls)
                with ThreadPoolExecutor(max_workers=1) as pool:
                    pending=pool.submit(get,c[2])
                    deadline=time.monotonic()+3
                    while len(server.calls)==before and time.monotonic()<deadline:time.sleep(.01)
                    assert len(server.calls)>before and not pending.done()
                    assert request(c[2],"/health").status==200
                    assert request(c[2],PATH,AUTH)==json_response(503,{"detail":"bilibili discovery busy"})
                    assert pending.result(timeout=8)["activities"]["items"]
            finally:f.stop(c)
            print("PASS bounded independent discovery worker while upstream slow",flush=True)
            clear();server.delay=3
            c=launch(f.C)
            try:
                before=len(server.calls)
                sock=socket.create_connection(("127.0.0.1",c[2]),timeout=2)
                try:
                    sock.sendall((f"GET {PATH} HTTP/1.1\r\nHost: 127.0.0.1:{c[2]}\r\n"
                                  f"x-videoroll-v2-internal-token: {f.TOKEN}\r\nConnection: close\r\n\r\n").encode())
                    deadline=time.monotonic()+2
                    while len(server.calls)==before and time.monotonic()<deadline:time.sleep(.01)
                    assert len(server.calls)==before+1
                finally:sock.close()
                server.delay=0
                deadline=time.monotonic()+3
                while time.monotonic()<deadline:
                    result=request(c[2],PATH,AUTH)
                    if result.status!=503:break
                    time.sleep(.03)
                assert result.status==200 and result.body["activities"]["items"]
                assert len(server.calls)==before+4,server.calls[before:]
            finally:f.stop(c)
            print("PASS disconnected discovery cancels upstream and recycles bounded slot",flush=True)

            # Invalid test gate fails closed, no production base or real HTTP.
            before=len(server.calls)
            f.env_for=lambda r,d:dict(old(r,d),VIDEOROLL_V2_TEST_BILI_DISCOVERY_BASE=ORIGIN+"/bad",
                    VIDEOROLL_V2_ALLOW_TEST_BILI_DISCOVERY_LOOPBACK="true")
            pair=[]
            try:
                for binary in (f.RUST,f.C):pair.append(launch(binary))
                r,c=[get(x[2]) for x in pair];equivalent(r,c)
                assert not r["ranking"]["items"] and not r["activities"]["items"]
                assert len(server.calls)==before
            finally:
                for x in reversed(pair):f.stop(x)
            print("PASS invalid test origin rejected before any upstream call",flush=True)
    finally:
        f.env_for=old;server.shutdown();server.server_close();worker.join(3)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
