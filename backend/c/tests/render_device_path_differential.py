#!/usr/bin/env python3
"""Real Rust/C legacy render-device catchall path, exact once decoding."""
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import quote
from uuid import uuid4

import source_recovery_differential as fixture
from read_precision_differential import request
from http_decoded_path_differential import call


def main():
    old_env=fixture.env_for
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-device-path-diff-") as directory:
            root=Path(directory)
            fixture.env_for=lambda root,db:dict(old_env(root,db),VIDEOROLL_V2_ALLOW_V1_RENDER_CONTROL="true")
            instances=[]
            try:
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                worker=str(uuid4())
                ids=["software:cpu","qsv:intel","nvidia:GPU-12345678-1234-1234-1234-123456789abc",
                     "qsv%3Aintel","literal%","linux:/dev/dri/renderD128","设备 % 测试",
                     "qsv%2Fintel","qsv/intel","gpu?# +&;","x"*256,"设"*85+"x"]
                resources=json.dumps({"devices":[{"id":value} for value in ids]},ensure_ascii=False)
                fixture.sql(f"""INSERT INTO render_workers(id,worker_key,name,platform,last_seen_at,resources,labels)
                  VALUES('{worker}','precision-device','Fixture','linux','2099-01-01T00:00:00Z',
                    '{resources}'::jsonb,'{{}}')""")
                def labels():
                    return json.loads(fixture.sql(f"SELECT labels::text FROM render_workers WHERE id='{worker}'"))
                def snapshot():
                    return fixture.sql(f"SELECT to_jsonb(w)::text FROM render_workers w WHERE id='{worker}'")
                base=f"/render-management/workers/{worker}/devices/"
                for value in ids:
                    # JS encodeURIComponent on the actual frontend encodes ':',
                    # '/', '%' and every non-ASCII UTF-8 byte. Match that shape.
                    path=base+quote(value,safe="~!*'()-.")+"?ignored=1"
                    replies=[]
                    for p in instances:
                        fixture.sql(f"UPDATE render_workers SET labels='{{}}' WHERE id='{worker}'")
                        reply=request(p[2],path,method="PATCH",payload={"enabled":False})
                        assert reply[0]==200,(value,reply)
                        assert labels()=={"disabled_render_device_ids":[value]},(value,labels())
                        replies.append(reply)
                        reply=request(p[2],path,method="PATCH",payload={"enabled":True})
                        assert reply[0]==200 and labels()=={"disabled_render_device_ids":[]},(value,reply)
                        replies.append(reply)
                    assert replies[0]==replies[2] and replies[1]==replies[3],(value,replies)
                print(f"PASS {len(ids)} real paired device IDs, disable+enable exact DTO and distinct stored labels",flush=True)
                before=snapshot()
                for value in ("unknown","x"*257,"设"*86):
                    path=base+quote(value,safe="")
                    replies=[request(p[2],path,method="PATCH",payload={"enabled":False}) for p in instances]
                    assert replies[0][0]==replies[1][0] and replies[0][0] in (400,404),(value,replies)
                    # Existing business-error prefix differs; this fix is only
                    # identity decoding and does not alter those envelopes.
                    assert snapshot()==before
                for value in ("qsv%FFintel","qsv%00intel"):
                    replies=[call(p[2],"/api/v1"+base+value,"PATCH",body=b'{"enabled":false}') for p in instances]
                    assert all(r[0] is None or r[0]>=400 for r in replies),(value,replies)
                    assert snapshot()==before
                for p in instances:
                    reply=request(p[2],base+"qsv%253Aintel",False,method="PATCH",payload={"enabled":False})
                    assert reply==(401,"application/json",{"detail":"not authorized"}),reply
                assert snapshot()==before
                print("PASS unknown/overlength/invalid UTF-8/NUL/unauthorized device paths reject without label or row change",flush=True)
            finally:
                for p in reversed(instances):
                    fixture.stop(p)
    finally:
        fixture.env_for=old_env
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__":
    main()
