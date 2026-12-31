"""Bounded YouDub bridge supervision against a private synthetic helper."""
from pathlib import Path
from uuid import NAMESPACE_OID, uuid5
import json
import os
import subprocess
import tempfile
import time

binary=Path(os.environ["VIDEOROLL_C_TEST_BINARY"]).parent/"vr_terminal_youdub_bridge_core_test"
flow="b0000000-0000-4000-8000-000000000021"
native=str(uuid5(NAMESPACE_OID,f"VideoRoll-v2-YouDub:{flow}"))

def invoke(runtime,bridge,case,mode="normal",timeout=3000):
    env=dict(os.environ,TEST_YOUDUB_CASE=case,VIDEOROLL_YOUDUB_RUNTIME="/invalid-stale-runtime",
             VIDEOROLL_YOUDUB_STATUS_PROTOCOL="stale")
    return json.loads(subprocess.check_output([str(binary),"/usr/bin/python3",str(bridge),str(runtime),
         flow,native,mode,str(timeout)],env=env,text=True,timeout=10))

def dead(pid):
    path=Path(f"/proc/{pid}/stat")
    if not path.exists():return True
    try:return path.read_text().split(") ",1)[1][0]=="Z"
    except FileNotFoundError:return True

with tempfile.TemporaryDirectory(prefix="vr-youdub-bridge-") as tmp:
    root=Path(tmp);runtime=root/"runtime";runtime.mkdir()
    bridge=root/"fake.py"
    bridge.write_text("""import json,os,subprocess,sys,time
from pathlib import Path
root=Path(os.environ['VIDEOROLL_YOUDUB_RUNTIME'])
assert 'vr-youdub-bridge-' in str(root)
assert os.environ['VIDEOROLL_YOUDUB_STATUS_PROTOCOL']=='2'
assert sys.argv[1]=='--cleanup-completed' and sys.argv[2]=='--task-id' and sys.argv[4]=='--job-id'
(root/'started').write_text('yes')
case=os.environ['TEST_YOUDUB_CASE']
if case=='success':
 print('progress')
 print('\u3000{"eligible":false,"eligible":true,"deleted_dirs":3,"deleted_bytes":8192}\u0085')
 print('non-json trailing progress')
elif case=='ineligible': print('{"eligible":false,"deleted_dirs":0,"deleted_bytes":0}')
elif case=='contradiction': print('{"eligible":false,"deleted_dirs":1,"deleted_bytes":0}')
elif case=='missing': print('{"eligible":true}')
elif case=='failed':
 print('{"eligible":true,"deleted_dirs":0,"deleted_bytes":0,"cleanup_status":"failed"}')
 sys.exit(45)
elif case=='failure':
 print('{"eligible":true,"deleted_dirs":9,"deleted_bytes":9}',flush=True)
 sys.exit(3)
elif case=='invalid': sys.stdout.buffer.write(b'\\\\xff{"eligible":true}\\\\n')
elif case=='oversize': print('a'*1048600)
elif case=='wait':
 child=subprocess.Popen([sys.executable,'-c','import time;time.sleep(30)'])
 (root/'child.pid').write_text(str(child.pid))
 time.sleep(30)
""")
    result=invoke(runtime,bridge,"success")
    assert result=={"status":0,"eligible":True,"dirs":3,"bytes":8192},result
    result=invoke(runtime,bridge,"ineligible")
    assert result=={"status":5,"eligible":False,"dirs":0,"bytes":0},result
    assert invoke(runtime,bridge,"failed")["status"]==7
    for case in ("failure","invalid","oversize","contradiction","missing"):
        result=invoke(runtime,bridge,case)
        assert result=={"status":4,"eligible":False,"dirs":0,"bytes":0},(case,result)
    (runtime/"started").unlink()
    result=invoke(runtime,bridge,"success","guard")
    assert result["status"]==3 and not (runtime/"started").exists(),result
    for mode,timeout,expected in (("timeout",1200,4),("cancel",5000,2),("heartbeat",8000,3)):
        (runtime/"child.pid").unlink(missing_ok=True)
        result=invoke(runtime,bridge,"wait",mode,timeout)
        assert result=={"status":expected,"eligible":False,"dirs":0,"bytes":0},(mode,result)
        pid=int((runtime/"child.pid").read_text())
        deadline=time.monotonic()+3
        while not dead(pid):
            assert time.monotonic()<deadline,(mode,pid)
            time.sleep(.05)
print("PASS YouDub bridge args, environment, last JSON, bounds, cancellation, lease loss and child cleanup")
