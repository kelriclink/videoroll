"""Status-only synthetic framed broker, no model or real IPC root."""
import json
import pathlib
import socket
import struct
import subprocess
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.request import Request, urlopen
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_task_queue_differential as queue
import subtitle_queue_async as async_test
import subtitle_broker_differential as broker

class Mock:
    def __init__(self,root):
        path=root/".asr-broker-v1";path.mkdir(mode=0o700)
        self.sock=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
        self.sock.bind(str(path/"ipc.sock"));self.sock.listen(16);self.sock.settimeout(.2)
        self.mode="good";self.payload=b"{}";self.requests=[];self.errors=[]
        self.done=False;self.thread=threading.Thread(target=self.serve,daemon=True);self.thread.start()
    def recv(self,s,n):
        b=b""
        while len(b)<n:
            a=s.recv(n-len(b));assert a
            b+=a
        return b
    def handle(self,s):
        try:
            with s:
                s.settimeout(4)
                n=struct.unpack(">I",self.recv(s,4))[0]
                assert n==15
                body=self.recv(s,n)
                assert json.loads(body)=={"op":"status"},body
                self.requests.append(body)
                mode,payload=self.mode,self.payload
                if mode=="timeout":time.sleep(2.5);return
                if mode=="zero":s.sendall(b"\x00"*4);return
                if mode=="oversize":s.sendall(struct.pack(">I",12*1024*1024+1));return
                if mode=="short":s.sendall(struct.pack(">I",900)+b"{}");return
                frame=struct.pack(">I",len(payload))+payload
                if mode=="fragment":
                    for part in (frame[:1],frame[1:3],frame[3:5],frame[5:13],frame[13:]):
                        s.sendall(part);time.sleep(.01)
                else:s.sendall(frame)
        except (BrokenPipeError,ConnectionResetError):
            pass
        except Exception as e:self.errors.append(repr(e))
    def serve(self):
        while not self.done:
            try:s,_=self.sock.accept()
            except socket.timeout:continue
            except OSError:break
            threading.Thread(target=self.handle,args=(s,),daemon=True).start()
    def close(self):
        self.done=True;self.sock.close();self.thread.join(1)

def main():
    instances=[]
    try:
        db=fixture.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-asr-queue-") as tmp:
            root=pathlib.Path(tmp);mock=Mock(root)
            try:
                for binary in (fixture.RUST,fixture.C):
                    instances.append(fixture.start(binary,root,db))
                    instances.append(read.service(binary,root,db))
                def call(i,auth=True):
                    prefix,h=("/api/v1",read.API) if i%2==0 else ("",read.HEADER)
                    status,data=read.call(instances[i][2],prefix+queue.P,h if auth else {})
                    assert status==(200 if auth else 401),(i,status,data)
                    return data
                def pair():
                    result=None
                    for i,j in ((0,2),(1,3)):
                        a=call(i);b=call(j);queue.compare(a,b);result=b
                    return result
                pair()
                assert not mock.requests,"no task must not cause status request"
                queue.seed()
                fixture.sql("UPDATE vr2_jobs SET state='running',lease_until=now()+interval '2 days' WHERE stage='subtitle' AND state='pending'")
                jid=fixture.sql("SELECT id FROM vr2_jobs WHERE stage='subtitle' AND state='running'")
                assert len(jid)==36
                before=broker.snapshot()
                for mode in ("good","fragment"):
                    mock.mode=mode
                    mock.payload=json.dumps({"ok":True,"result":{"backends":[
                      {"admission_waits":[{"job_id":jid,"wait_ms":123},{"job_id":"not-a-uuid","wait_ms":456}]},
                      {"admission_waits":[{"job_id":jid,"wait_ms":18446744073709551615},
                                          {"job_id":None,"wait_ms":88}]}
                    ]}}).encode()
                    data=pair()
                    target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                    assert target["gpu_admission_wait_ms"]==18446744073709551615 and target["waiting_reason"]=="等待 ASR 推理资源",target
                    legacy=[row for row in data["tasks"] if row["state"]=="running" and row["stage"]=="subtitle" and row["native_job_id"] is None]
                    assert legacy and legacy[0]["gpu_admission_wait_ms"]==88
                mock.mode="good"
                for waitvalue in ({"complex":[1,"测试",None]},None):
                    mock.payload=json.dumps({"ok":True,"result":{"backends":[{"admission_waits":[{"job_id":jid,"wait_ms":waitvalue}]}]}}).encode()
                    data=pair();target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                    assert target["gpu_admission_wait_ms"]==waitvalue
                # Missing wait_ms maps Value::Null. Repeated known fields use final value.
                mock.payload=('{"ok":false,"ok":true,"result":{"backends":[{"admission_waits":[{"job_id":"wrong","job_id":"'+jid+'"}]}]}}').encode()
                data=pair();target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                assert target["gpu_admission_wait_ms"] is None
                # Original serde_json accepts at most 127 nested containers,
                # including ignored values. Test the exact boundary and much
                # deeper malicious frames, not just a parser rejection.
                begin=('{"ok":true,"result":{"backends":[{"admission_waits":[{"job_id":"'+jid+'","wait_ms":').encode()
                end=b'}]}]}}'
                def deep(n):return b"["*n+b"7"+b"]"*n
                mock.payload=begin+deep(121)+end
                data=pair();target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                assert "gpu_admission_wait_ms" in target
                for n in (122,6000):
                    mock.payload=begin+deep(n)+end
                    data=pair()
                    assert all("gpu_admission_wait_ms" not in row for row in data["tasks"])
                    for i in range(4):async_test.health(instances[i][2])
                # Root object is depth 1; ignored 126 levels is legal, 127 is not.
                for n in (126,127,6000):
                    mock.payload=b'{"ignored":'+deep(n)+b','+begin[1:]+b'42'+end
                    data=pair();target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                    assert ("gpu_admission_wait_ms" in target)==(n==126),(n,target)
                    for i in range(4):async_test.health(instances[i][2])
                quoted="["*600+"{"+'\\'+'"'+"]"*600
                mock.payload=begin+json.dumps(quoted).encode()+end
                data=pair();target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                assert target["gpu_admission_wait_ms"]==quoted
                # Check raw output for no duplicate keys, not just parsed
                # equality (Python JSON loading would silently keep last).
                mock.payload=begin+br'{"x":{"old":true},"\u0078":[{"a":1,"a":2}],"\u0000a":1,"\u0000a":3}' +end
                data=pair();target=next(row for row in data["tasks"] if row["native_job_id"]==jid)
                assert target["gpu_admission_wait_ms"]=={"x":[{"a":2}],"\x00a":3}
                def no_duplicates(pairs):
                    result={}
                    for k,v in pairs:
                        assert k not in result,("duplicate emitted key",k)
                        result[k]=v
                    return result
                for i in range(4):
                    prefix,h=("/api/v1",read.API) if i%2==0 else ("",read.HEADER)
                    with urlopen(Request(f"http://127.0.0.1:{instances[i][2]}{prefix}{queue.P}",headers=h),timeout=7) as reply:
                        result=json.loads(reply.read(),object_pairs_hook=no_duplicates)
                    target=next(row for row in result["tasks"] if row["native_job_id"]==jid)
                    assert target["gpu_admission_wait_ms"]=={"x":[{"a":2}],"\x00a":3}
                for payload in (b"{oops",b'{"ok":false}',b'{"ok":true,"result":{"backends":null}}',b'[]'):
                    mock.payload=payload
                    data=pair()
                    assert all("gpu_admission_wait_ms" not in r for r in data["tasks"])
                for mode in ("zero","oversize","short"):
                    mock.mode=mode
                    data=pair();assert all("gpu_admission_wait_ms" not in r for r in data["tasks"])
                mock.mode="timeout"
                # Concurrent C health remains responsive even when broker drips/stalls;
                # both binaries' entire status exchange expires around 2s.
                for i in range(4):
                    start=time.monotonic()
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        req=pool.submit(call,i)
                        time.sleep(.15)
                        async_test.health(instances[i][2])
                        data=req.result(timeout=5)
                    elapsed=time.monotonic()-start
                    assert 1.8<=elapsed<=4.0,(i,elapsed)
                    assert all("gpu_admission_wait_ms" not in r for r in data["tasks"])
                count=len(mock.requests)
                for i in range(4):call(i,False)
                assert len(mock.requests)==count
                assert not mock.errors,mock.errors
                assert before==broker.snapshot()
                print("PASS native+legacy overlay, duplicate order and arbitrary/null JSON, strict status-only framing and failure/timeout fallback, auth, responsive health, DB unchanged",flush=True)
            finally:mock.close()
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
