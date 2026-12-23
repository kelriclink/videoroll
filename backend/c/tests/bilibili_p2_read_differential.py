#!/usr/bin/env python3
"""P2 state read, original native and historical projections, private fixture."""
import argparse
import json
import pathlib
import subprocess
import tempfile
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from uuid import uuid4
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,seed,snapshot,call,js
from manual_publish_admission_differential import start_trace,stop_trace,assert_trace

def get(port,t,p,auth=True,query="",method="GET"):
    h={"x-videoroll-v2-internal-token":f.TOKEN} if auth else {}
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/api/v1/tasks/{t}/publish_jobs/{p}/p2"+query,headers=h,method=method),timeout=10)
    except HTTPError as e:r=e
    with r:
        raw=r.read()
        try:v=json.loads(raw)
        except ValueError:v=raw.decode("utf-8","replace")
        return r.status,v,r.headers.get("Content-Type")

def main():
    parser=argparse.ArgumentParser();parser.add_argument("--fixture-netns",action="store_true",required=True);parser.add_argument("--baseline",action="store_true");a=parser.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    orig=f.env_for;f.env_for=lambda root,db:dict(orig(root,db),VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="true",VIDEOROLL_V2_NATIVE_OUTBOX_ONLY="false")
    rust=c=None
    with tempfile.TemporaryDirectory(prefix="vr-p2-read-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);rust=start_trace(root,db);c=f.start(f.C,root,db)
            count=0
            def pair(name,t,p,**kw):
                nonlocal count
                x=get(rust[2],t,p,**kw);y=get(c[2],t,p,**kw);count+=1
                if a.baseline:print("BASELINE",name,x,y[0],flush=True)
                else:assert x==y,(name,x,y)
                return x
            fixture=seed(810001);t,p,d,k=fixture
            assert call(rust[2],fixture,{"dubbing_job_id":d})[0]==200
            original=snapshot(fixture)
            pair("native pending",t,p)
            assert snapshot(fixture)==original
            for state in ("queued","uploading","uploaded","submitting","unknown","published","failed"):
                f.sql(f"""UPDATE vr2_bilibili_p2_appends SET state='{state}',attempt=7,
                  uploaded_filename='fixture.mp4',uploaded_cid=41002,last_error='synthetic',
                  operator_evidence='synthetic evidence',claimed_at='2026-02-03T12:34:56.123456+08',
                  finished_at='2026-02-03T12:34:56.123+08',created_at='2026-02-03T12:34:56+08',
                  updated_at='2026-02-03T12:34:56.000001+08' WHERE publish_job_id='{p}'""")
                before=snapshot(fixture);pair(state,t,p);assert before==snapshot(fixture)
            pair("valid uppercase",t.upper(),p.upper());pair("simple",t.replace("-",""),p.replace("-",""))
            pair("braced","%7B"+t+"%7D","%7B"+p+"%7D");pair("urn","urn%3Auuid%3A"+t,"urn%3Auuid%3A"+p)
            pair("query",t,p,query="?foo=bar");pair("unauth",t,p,auth=False);pair("unauth bad","bad","bad",auth=False)
            pair("bad task","bad",p);pair("bad publish",t,"bad");pair("missing task",str(uuid4()),p)
            pair("missing append",t,str(uuid4()));other=seed(810002);pair("different task",other[0],p)
            # Historic row uses original visible Python task and public dubbing id.
            historic=seed(810003,owner="python");ht,hp,hd,hk=historic
            public=str(uuid4());recovery=str(uuid4())
            f.sql(f"""DELETE FROM operation_inbox WHERE id='{hp}';
              INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,result_json,completed_at)
              VALUES('{recovery}','fixture-historical-render:{recovery}','rust-historical-p2-render','{ht}','completed','{{}}','{{}}',now());
              INSERT INTO operation_inbox(id,operation_key,runtime_engine,task_id,status,request_json,completed_at,p2_dubbing_job_id,p2_aid,p2_output_video_key,p2_title,p2_state,p2_attempt,p2_created_at)
              VALUES('{hp}','fixture-historical:{hp}','rust-historical-p2-append','{ht}','completed',{js({"publish_job_id":hp,"historical_dubbing_id":public})},now(),'{recovery}',810003,'{hk}','historic','unknown',1,now());""")
            before=snapshot(historic);pair("historical public id",ht,hp);assert snapshot(historic)==before
            for value in (None,"bad"):
                req={"publish_job_id":hp}
                if value is not None:req["historical_dubbing_id"]=value
                f.sql(f"UPDATE operation_inbox SET request_json={js(req)} WHERE id='{hp}'")
                before=snapshot(historic);x=pair("corrupt historical public id",ht,hp);assert x[0]==500 and before==snapshot(historic)
            pair("encoded question",t,p+"%3Ffake");pair("encoded hash",t,p+"%23fake")
            # A visible historical task must not need native jobs.
            f.sql(f"DELETE FROM operation_inbox WHERE task_id='{ht}' AND runtime_engine='rust-v2'")
            f.sql(f"UPDATE operation_inbox SET request_json={js({"publish_job_id":hp,"historical_dubbing_id":public})} WHERE id='{hp}'")
            before=snapshot(historic);pair("visible without native jobs",ht,hp);assert before==snapshot(historic)
            print("PASS P2 read cases",count,flush=True)
        finally:
            if c:f.stop(c)
            if rust:stop_trace(rust);assert_trace(rust[3])
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
