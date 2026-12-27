"""Exercise terminal cleanup keyset pages against disposable PostgreSQL."""
from contextlib import ExitStack
from pathlib import Path
from uuid import UUID
import json
import os
import subprocess
import tempfile

import source_recovery_differential as f
from bilibili_p2_admission_differential import init

def uid(number):
    return str(UUID(int=number))

def page(db,*cursor):
    env=dict(os.environ,VIDEOROLL_TEST_DATABASE_URL=db)
    return json.loads(subprocess.check_output([str(f.C.parent/"vr_terminal_cleanup_page_core_test"),*cursor],
                                               env=env,text=True,timeout=10))

def main():
    with ExitStack() as stack:
        root=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="vr-terminal-page-")))
        db=init(root)
        # Include many identical timestamps so pagination depends on UUID as
        # well as time. All work is in the disposable database.
        f.sql("""INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
          SELECT lpad(to_hex(i),32,'0')::uuid,'local','own','failed','rust','2026-01-01Z'
          FROM generate_series(1,140) AS i;
          INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
          SELECT lpad(to_hex(i),32,'0')::uuid,'local','own','failed','rust','2026-01-01Z'
          FROM generate_series(1001,1008) AS i;
          UPDATE tasks SET status='published' WHERE id=lpad(to_hex(139),32,'0')::uuid;
          UPDATE tasks SET status='canceled' WHERE id=lpad(to_hex(140),32,'0')::uuid;
          UPDATE tasks SET status='canceled',stopped_status='rendered' WHERE id=lpad(to_hex(1006),32,'0')::uuid;
          UPDATE tasks SET status='created' WHERE id=lpad(to_hex(1007),32,'0')::uuid;
          UPDATE tasks SET status='canceled' WHERE id=lpad(to_hex(1008),32,'0')::uuid;
          INSERT INTO assets(id,task_id,kind,storage_key)
            VALUES(gen_random_uuid(),lpad(to_hex(1),32,'0')::uuid,'video_raw','raw/fixture/a');
          INSERT INTO subtitles(id,task_id,format,storage_key)
            VALUES(gen_random_uuid(),lpad(to_hex(2),32,'0')::uuid,'srt','sub/fixture/a');
          INSERT INTO subtitle_jobs(id,task_id,status)
            VALUES(gen_random_uuid(),lpad(to_hex(1001),32,'0')::uuid,'running');
          INSERT INTO render_jobs(id,task_id,status)
            VALUES(gen_random_uuid(),lpad(to_hex(1002),32,'0')::uuid,'queued');
          INSERT INTO dubbing_jobs(id,task_id,status)
            VALUES(gen_random_uuid(),lpad(to_hex(1003),32,'0')::uuid,'preview_ready');
          INSERT INTO operation_inbox(id,task_id,operation_key,status)
            VALUES(gen_random_uuid(),lpad(to_hex(1004),32,'0')::uuid,'terminal-fixture','processing');
          INSERT INTO vr2_workflows(id,task_id,generation,state)
            VALUES(gen_random_uuid(),lpad(to_hex(1005),32,'0')::uuid,1,'paused')""")
        first=page(db)["rows"]
        assert len(first)==128 and [row["id"] for row in first]==[uid(i) for i in range(1,129)],first
        assert first[0]["has_rows"] and first[1]["has_rows"] and not first[2]["has_rows"]
        # A task becomes active between pages. Another task appears after the
        # cursor, which must not hide later candidates.
        f.sql("""INSERT INTO subtitle_jobs(id,task_id,status)
             VALUES(gen_random_uuid(),lpad(to_hex(130),32,'0')::uuid,'running');
             INSERT INTO tasks(id,source_type,source_license,status,runtime_owner,updated_at)
             VALUES(lpad(to_hex(2000),32,'0')::uuid,'local','own','failed','rust','2026-01-01Z')""")
        second=page(db,first[-1]["updated"],first[-1]["id"])["rows"]
        expected=[129,*range(131,141),1008,2000]
        assert [row["id"] for row in second]==[uid(i) for i in expected],second
        assert page(db,second[-1]["updated"],second[-1]["id"])["rows"]==[]
        assert "error" in page(db,"2026-01-01Z","not-a-uuid")
        print("PASS keyset pagination, same-time ordering and newly active task")
        print("PASS active subtitle, render, dubbing, inbox and workflow exclusions")
        print("PASS resumable canceled exclusion and asset/subtitle indicators")


if __name__=="__main__":
    try:
        main()
    finally:
        if f.created:
            subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
