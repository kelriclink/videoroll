#!/usr/bin/env python3
"""Typed standalone login cancel vs original Axum; no checker or browser."""
import argparse,json,os,pathlib,subprocess,tempfile
from concurrent.futures import ThreadPoolExecutor
from uuid import uuid4
from urllib.request import Request,urlopen
from urllib.error import HTTPError
from http.client import RemoteDisconnected
import sau_direct_intake_fixture as d
import source_recovery_differential as f
from bilibili_p2_admission_differential import init,js

PRIVATE="FAKE-PRIVATE-CREDENTIAL-MUST-NOT-LEAK"
REQ={"platform":"douyin","account_name":"合成账户","browser_url":"/social-login/test?x=1","snapshot":PRIVATE}
def request(port,id,auth=d.TOKEN,method="DELETE"):
    headers={"x-videoroll-internal-token":auth} if auth else {}
    try:r=urlopen(Request(f"http://127.0.0.1:{port}/login-sessions/{id}",method=method,headers=headers),timeout=12)
    except HTTPError as e:r=e
    with r:return r.status,json.load(r)
def seed(status,engine="rust-sau-login",result=None,req=REQ):
    id=str(uuid4())
    completed="TIMESTAMPTZ '2026-01-02 03:04:05.123456+00'" if status=="completed" else "NULL"
    lease="'fixture-lease'" if status=="processing" else "NULL"
    expiry="TIMESTAMPTZ '2026-01-03 03:04:05.123456+00'" if status=="processing" else "NULL"
    f.sql(f"""INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json,created_at,updated_at,completed_at,lease_owner,lease_until,attempt_count,last_error,available_at,bili_sync_next_attempt_at,bili_sync_reference_deadline)
        VALUES('{id}','fixture-cancel:{id}','{engine}','{status}',{js(req)},{js(result) if result is not None else 'NULL'},
        TIMESTAMPTZ '2026-01-01 03:04:05.123+08',TIMESTAMPTZ '2026-01-01 03:04:06+08',{completed},{lease},{expiry},2,'synthetic error',TIMESTAMPTZ '2026-01-01 04:00:00+00',TIMESTAMPTZ '2026-01-01 04:00:00+00',TIMESTAMPTZ '2026-01-08 04:00:00+00')""")
    return id
def state(id):
    return json.loads(f.sql(f"SELECT to_jsonb(o)::text FROM operation_inbox o WHERE id='{id}'"))
def normalize(body,row,id,status):
    row=dict(row);body=dict(body)
    row["id"]=body["id"]="ID";row["operation_key"]="KEY"
    if status in ("pending","processing"):row["updated_at"]="NOW"
    if status=="pending":row["completed_at"]=body["finished_at"]="NOW"
    return body,row
def assert_transition(before,after,body,status):
    assert set(body)=={"id","platform","account_name","state","message","browser_url","created_at","finished_at"}
    assert PRIVATE not in str(body)
    expected=dict(before)
    if status=="pending":
        expected.update(status="completed",result_json={"state":"canceled","message":"login canceled"},completed_at=after["completed_at"],updated_at=after["updated_at"])
        assert after["completed_at"]==after["updated_at"] and after["updated_at"]!=before["updated_at"]
        assert body["state"]=="canceled" and body["finished_at"]
    elif status=="processing":
        expected.update(result_json={"state":"canceling","message":"login canceled"},updated_at=after["updated_at"])
        assert after["updated_at"]!=before["updated_at"] and body["finished_at"] is None and body["state"]=="canceling"
    assert after==expected
def main():
    p=argparse.ArgumentParser();p.add_argument("--fixture-netns",action="store_true",required=True);p.parse_args()
    assert len(f.sh("ip","-o","link","show").splitlines())==1 and not f.sh("ip","route","show")
    d.RUST=pathlib.Path(os.environ["VIDEOROLL_RUST_TEST_BINARY"]).resolve()
    d.DRIVER=pathlib.Path(os.environ["VIDEOROLL_SAU_LOGIN_CANCEL_FIXTURE"]).resolve()
    rust=None
    with tempfile.TemporaryDirectory(prefix="vr-sau-intake-") as tmp:
        root=pathlib.Path(tmp)
        try:
            db=init(root);marker=uuid4().hex
            f.sql(f"CREATE TABLE sau_direct_intake_fixture_marker(marker text PRIMARY KEY);INSERT INTO sau_direct_intake_fixture_marker VALUES('{marker}')")
            rust=d.launch(root,db,marker);port=rust[2]
            def driver(id):return d.driver(root,db,marker,id)
            for status,result,req in (
                ("pending",{"state":"starting","private":PRIVATE},REQ),
                ("processing",{"state":"running","message":"browse","private":PRIVATE},REQ),
                ("processing",{"state":"canceling"},REQ),
                ("completed",{"state":"succeeded","message":"完成","private":PRIVATE},REQ),
                ("completed",None,{}),
                ("completed",{"state":12,"message":{"nested":True}},REQ),
                ("failed",{"state":"failed","message":"error"},REQ)):
                rid=seed(status,result=result,req=req);rb=state(rid)
                rr=request(port,rid);ra=state(rid)
                # Preserve original single active login unique index; compare
                # sequential isolated rows rather than disabling its invariant.
                f.sql(f"DELETE FROM operation_inbox WHERE id='{rid}'")
                cid=seed(status,result=result,req=req);cb=state(cid)
                cr=driver(cid);ca=state(cid)
                assert rr[0]==cr[0]==200,(rr,cr)
                assert_transition(rb,ra,rr[1],status);assert_transition(cb,ca,cr[1],status)
                rn,cn=normalize(rr[1],ra,rid,status),normalize(cr[1],ca,cid,status)
                assert rn==cn,(rr,cr,{k:(rn[1][k],cn[1][k]) for k in rn[1] if rn[1][k]!=cn[1][k]})
                assert request(port,cid,method="GET")==cr
                if status!="processing":
                    assert driver(cid)==cr and state(cid)==ca
                f.sql(f"DELETE FROM operation_inbox WHERE id='{cid}'")
            for status in ("pending","processing","completed"):
                id=seed(status,"rust-sau-check")
                before=state(id);assert request(port,id)==driver(id)==(404,{"detail":"resource not found: login session not found"})
                assert state(id)==before
            id=str(uuid4());assert request(port,id)==driver(id)==(404,{"detail":"resource not found: login session not found"})
            id=seed("pending");before=state(id)
            assert request(port,id,auth="bad")[0]==403 and request(port,id,auth="")[0]==401 and state(id)==before
            f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
            # Mixed callers serialize the pending row and preserve one terminal timestamp.
            id=seed("pending",result={"state":"starting"})
            before=state(id)
            with ThreadPoolExecutor(max_workers=6) as ex:
                replies=[ex.submit(request,port,id) if k%2 else ex.submit(driver,id) for k in range(6)]
                replies=[r.result() for r in replies]
            assert all(r==replies[0] and r[0]==200 for r in replies),replies
            assert_transition(before,state(id),replies[0][1],"pending")
            # SQLx reads the entire post-update request and result JSONB.
            # Values outside its f64 or depth limits fail even when ignored
            # by the public DTO. Keep the original unique active constraint.
            def nested(n):
                v=0
                for _ in range(n):v=[v]
                return v
            for bad in (10**309,nested(128)):
                for status,req,result in (("pending",{**REQ,"ignored":bad},None),
                                          ("processing",{**REQ,"ignored":bad},{}),
                                          ("completed",REQ,{"state":"succeeded","ignored":bad})):
                    for engine in ("rust","c"):
                        id=seed(status,req=req,result=result);before=state(id)
                        out=request(port,id) if engine=="rust" else driver(id)
                        assert out==(500,{"detail":"internal server error"}) and state(id)==before,(status,engine,out)
                        f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
                # A pending/processing invalid OLD result is overwritten
                # before decode; it must NOT be rejected by the new guard.
                for status in ("pending","processing"):
                    rows=[]
                    for engine in ("rust","c"):
                        id=seed(status,result={"state":"running","ignored":bad})
                        before=state(id);out=request(port,id) if engine=="rust" else driver(id)
                        assert out[0]==200,(status,engine,out)
                        after=state(id);assert_transition(before,after,out[1],status)
                        rows.append(normalize(out[1],after,id,status))
                        f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
                    assert rows[0]==rows[1],status
            # serde depth boundary: outer object plus 126 vs 127 arrays.
            for depth,expected in ((126,200),(127,500)):
                for engine in ("rust","c"):
                    id=seed("pending",req={**REQ,"ignored":nested(depth)})
                    before=state(id);out=request(port,id) if engine=="rust" else driver(id)
                    assert out[0]==expected,(depth,engine,out)
                    if expected==200:assert_transition(before,state(id),out[1],"pending")
                    else:assert state(id)==before
                    f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
            # Qualified integer extrema are exact; unsafe but potentially
            # valid floats/large finite integers hold 503 before commit.
            for raw in ({"x":1.5},{"x":2**64},{"x":-(2**63)-1}):
                id=seed("pending",req={**REQ,"ignored":raw});before=state(id)
                assert driver(id)[0]==503 and state(id)==before
                f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
            id=seed("pending",req={**REQ,"ignored":[2**64-1,-(2**63)]})
            before=state(id);out=driver(id);assert out[0]==200
            assert_transition(before,state(id),out[1],"pending")
            # Size bound is checked in SQL before pulling full text. Snapshot
            # by row hash to avoid copying oversized private fields into test logs.
            for col,status in (("request_json","pending"),("result_json","completed")):
                id=seed(status)
                f.sql(f"UPDATE operation_inbox SET {col}=jsonb_build_object('ignored',repeat('x',4194305)) WHERE id='{id}'")
                snap=lambda:f.sql(f"SELECT md5(to_jsonb(o)::text) FROM operation_inbox o WHERE id='{id}'")
                before=snap();assert driver(id)[0]==503 and snap()==before
                f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
            print("PASS full post-update JSONB invalid numeric/depth rollbacks, old invalid overwritten, depth 127/128, integer and size/float bounds",flush=True)
            # The Rust DTO also materializes both timestamps as Chrono UTC
            # DateTime. Validate final values, not the overwritten old
            # completion timestamp of a pending cancellation.
            def stamp(id,col,value):
                f.sql(f"UPDATE operation_inbox SET {col}=TIMESTAMPTZ '{value}' WHERE id='{id}'")
            for value in ("infinity","-infinity","294000-01-01 00:00:00+00"):
                for status,col in (("pending","created_at"),("processing","completed_at"),("completed","completed_at")):
                    for engine in ("rust","c"):
                        id=seed(status);stamp(id,col,value);before=state(id)
                        try:out=request(port,id) if engine=="rust" else driver(id)
                        except RemoteDisconnected:
                            # SQLx/Chrono may panic on PostgreSQL infinity or
                            # out-of-range timestamps; the original handler
                            # drops that connection rather than returns a DTO.
                            assert engine=="rust"
                            out=None
                            log=(root/"rust.log").read_text(errors="replace")
                            assert "panicked" in log,(value,status,col,log[-400:])
                            with urlopen(f"http://127.0.0.1:{port}/health",timeout=3) as probe:assert probe.status==200
                        assert (out==(500,{"detail":"internal server error"}) or (engine=="rust" and out is None)) and state(id)==before,(value,status,col,engine,out)
                        f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
                rows=[]
                for engine in ("rust","c"):
                    id=seed("pending");stamp(id,"completed_at",value);before=state(id)
                    out=request(port,id) if engine=="rust" else driver(id)
                    assert out[0]==200,(value,engine,out)
                    after=state(id);assert_transition(before,after,out[1],"pending")
                    rows.append(normalize(out[1],after,id,"pending"))
                assert rows[0]==rows[1],value
            for value in ("0001-01-01 00:00:00+00","9999-12-31 23:59:59.123456+00"):
                id=seed("completed");stamp(id,"created_at",value);stamp(id,"completed_at",value);before=state(id)
                rr=request(port,id);cr=driver(id)
                assert rr==cr and rr[0]==200 and state(id)==before,(value,rr,cr)
            for value in ("10000-01-01 00:00:00+00","0001-01-01 00:00:00+00 BC"):
                for status,col in (("pending","created_at"),("completed","completed_at")):
                    id=seed(status);stamp(id,col,value);before=state(id)
                    assert driver(id)[0]==503 and state(id)==before
                    rr=request(port,id);assert rr[0]==200,(value,status,col,rr)
                    f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
            print("PASS final Chrono timestamp invalid rollback/overwritten-old success, valid year 1/9999 and conservative 503 years",flush=True)
            # Both statement and commit failures must leave the complete prior row intact.
            f.sql("CREATE FUNCTION fixture_cancel_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'fixture cancellation rollback'; END;$$")
            for deferred in (False,True):
                timing="CONSTRAINT TRIGGER fixture_cancel_fail AFTER UPDATE" if deferred else "TRIGGER fixture_cancel_fail BEFORE UPDATE"
                clause=" DEFERRABLE INITIALLY DEFERRED" if deferred else ""
                f.sql(f"CREATE {timing} ON operation_inbox{clause} FOR EACH ROW EXECUTE FUNCTION fixture_cancel_fail()")
                try:
                    for status in ("pending","processing"):
                        for engine in ("rust","c"):
                            id=seed(status);before=state(id)
                            out=request(port,id) if engine=="rust" else driver(id)
                            assert out==(500,{"detail":"internal server error"}) and state(id)==before,(deferred,status,engine,out)
                            f.sql(f"DELETE FROM operation_inbox WHERE id='{id}'")
                finally:f.sql("DROP TRIGGER fixture_cancel_fail ON operation_inbox")
            f.sql("DROP FUNCTION fixture_cancel_fail()")
            # The fixture cannot be aimed at an ambient DB or wrong marker.
            env={"PATH":os.environ["PATH"],"VR_SAU_INTAKE_FIXTURE_ROOT":str(root),"VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db,"VR_SAU_INTAKE_FIXTURE_MARKER":marker}
            for override in ({"PGHOSTADDR":"127.0.0.1"},{"VR_SAU_INTAKE_FIXTURE_DATABASE_URL":db+"&port=5432"},{"VR_SAU_INTAKE_FIXTURE_MARKER":"0"*32}):
                p=subprocess.run([str(d.DRIVER),id],env=dict(env,**override),capture_output=True,timeout=5)
                assert p.returncode==2,(override,p.returncode)
            print("PASS typed standalone session cancel: seven full-row cases, four missing/wrong-engine, auth refusal, six mixed concurrent callers, eight statement/deferred rollback cases, private guards; no real browser")
        finally:
            if rust:d.stop(rust);d.trace(rust[3],root,d.RUST)
            if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],stdout=subprocess.DEVNULL,check=True)
if __name__=="__main__":main()
