"""Test terminal cleanup candidate planning on disposable PostgreSQL."""
from contextlib import ExitStack
from pathlib import Path
from uuid import uuid4
import json
import os
import subprocess
import tempfile
import source_recovery_differential as f
from bilibili_p2_admission_differential import init


def plan(db,task,*orphans):
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db)
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_cleanup_plan_core_test"),task,*orphans],
                                              env=env,text=True,timeout=15))


def snapshot():
    return f.sql("""SELECT jsonb_build_object(
        'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
        'assets',(SELECT jsonb_agg(to_jsonb(a) ORDER BY id) FROM assets a),
        'subtitles',(SELECT jsonb_agg(to_jsonb(s) ORDER BY id) FROM subtitles s),
        'objects',(SELECT jsonb_agg(to_jsonb(o) ORDER BY storage_key) FROM storage_objects o),
        'refs',(SELECT jsonb_agg(to_jsonb(r) ORDER BY storage_key,owner_id) FROM storage_object_refs r))::text""")


def main():
    with ExitStack() as stack:
        root=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-plan-")))
        db=init(root)
        task,other=str(uuid4()),str(uuid4())
        own=f"raw/{task}/own.mp4"
        shared=f"raw/{task}/shared.mp4"
        foreign=f"raw/{other}/foreign.mp4"
        misc="misc/custom-file"
        orphan=f"final/{task}/orphan.mp4"
        native=f"v2/render/{task}/output.mp4"
        held=f"v2/raw/{task}/held.mp4"
        native_urn=f"v2/sub/URN:UUID:{task.upper()}/subtitle.srt"
        f.sql(f"""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner) VALUES
            ('{task}','local','own','failed','rust'),('{other}','local','own','failed','rust');
            INSERT INTO assets(id,task_id,kind,storage_key) VALUES
            (gen_random_uuid(),'{task}','video_raw','{own}'),
            (gen_random_uuid(),'{task}','video_raw','{shared}'),
            (gen_random_uuid(),'{task}','video_raw','{foreign}'),
            (gen_random_uuid(),'{task}','video_raw','{misc}'),
            (gen_random_uuid(),'{other}','video_raw','{shared}');
            INSERT INTO subtitles(id,task_id,format,storage_key)
            VALUES(gen_random_uuid(),'{task}','srt','{own}');
            INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until,manual_hold_until)
            VALUES('{native}','{"a"*64}',5,'live',now(),NULL),
                  ('{held}','{"a"*64}',5,'live',now(),now()+interval '1 hour'),
                  ('{native_urn}','{"a"*64}',5,'live',now(),NULL);
            INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)
            VALUES('{native}','task','{task}','fixture')""")
        before=snapshot()
        result=plan(db,task,orphan)
        assert result["ok"] and result["selected"] and result["terminal"] and not result["busy"],result
        assert result["fenced"] and result["batch_safe"] and result["assets"]==4 and result["subtitles"]==1,result
        keys={row["key"]:(row["kind"],row["explicit"]) for row in result["keys"]}
        assert keys=={own:(1,True),shared:(0,True),foreign:(0,True),misc:(1,True),
                      orphan:(1,False),native:(2,False),native_urn:(2,False),held:(0,False)},keys
        assert snapshot()==before
        print("PASS legacy ownership, shared references, native hold and deduplication",flush=True)
        # The native registry can contain many unrelated tasks. They must not
        # consume the current task's candidate budget.
        f.sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
             SELECT 'v2/raw/{other}/other-'||i,'{"a"*64}',1,'live',now()
             FROM generate_series(1,20005) AS i""")
        many=plan(db,task,orphan)
        assert many["ok"] and {r["key"] for r in many["keys"]}==set(keys),many
        f.sql(f"DELETE FROM storage_objects WHERE storage_key LIKE 'v2/raw/{other}/other-%'")
        assert snapshot()==before
        print("PASS unrelated native objects do not exhaust per-task budget",flush=True)
        f.sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
             SELECT 'v2/raw/{task}/over-'||i,'{"a"*64}',1,'live',now()
             FROM generate_series(1,1001) AS i""")
        over=plan(db,task,orphan)
        assert not over["ok"] and over["keys"]==[],over
        f.sql(f"DELETE FROM storage_objects WHERE storage_key LIKE 'v2/raw/{task}/over-%'")
        assert snapshot()==before
        print("PASS oversized task is retained without truncation",flush=True)

        bad=plan(db,task,f"final/{other}/foreign")
        assert not bad["ok"] and snapshot()==before,bad
        job=str(uuid4())
        f.sql(f"INSERT INTO subtitle_jobs(id,task_id,status) VALUES('{job}','{task}','running')")
        busy=plan(db,task,orphan)
        assert busy["ok"] and busy["busy"] and busy["keys"]==[],busy
        f.sql(f"DELETE FROM subtitle_jobs WHERE id='{job}'")
        f.sql(f"UPDATE tasks SET status='canceled',stopped_status='rendered' WHERE id='{task}'")
        stopped=plan(db,task,orphan)
        assert stopped["ok"] and not stopped["terminal"] and stopped["keys"]==[],stopped
        print("PASS active and resumable tasks remain protected",flush=True)

        f.sql(f"""UPDATE tasks SET status='published',stopped_status=NULL WHERE id='{task}';
            INSERT INTO publish_batches(id,task_id,state,expected_targets)
            VALUES(gen_random_uuid(),'{task}','active','[{{"platform":"bilibili","account_id":"fixture"}}]')""")
        before=snapshot()
        recent=plan(db,task,orphan)
        assert recent["ok"] and not recent["batch_safe"],recent
        assert next(row for row in recent["keys"] if row["key"]==native)["kind"]==0
        assert snapshot()==before
        f.sql(f"UPDATE publish_batches SET state='succeeded',finished_at=now()-interval '25 hours' WHERE task_id='{task}'")
        safe=plan(db,task,orphan)
        assert safe["ok"] and safe["batch_safe"],safe
        assert next(row for row in safe["keys"] if row["key"]==native)["kind"]==2
        print("PASS publication batch retention and settled batch handling",flush=True)


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
