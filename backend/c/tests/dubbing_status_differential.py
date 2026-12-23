#!/usr/bin/env python3
"""Native YouDub/MOSS read-only status actual Rust/C parity, no GPU or real runtime."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json, os, socket, subprocess, tempfile, threading, time
from uuid import uuid4

import source_recovery_differential as f
from http_read_contract_differential import AUTH, compare, exact, json_response, request

NATIVE="/api/v1/settings/dubbing/native"
SUMMARY="/api/v1/settings/dubbing"

class Resident:
    def __init__(self,path,payload,delay=0):
        self.path=path
        self.payload=payload
        self.delay=delay
        self.server=socket.socket(socket.AF_UNIX)
        self.server.bind(str(path))
        self.server.listen()
        self.server.settimeout(.1)
        self.stop=threading.Event()
        self.calls=[]
        self.thread=threading.Thread(target=self.loop,daemon=True)
    def loop(self):
        while not self.stop.is_set():
            try: peer,_=self.server.accept()
            except TimeoutError:continue
            except OSError:break
            threading.Thread(target=self.answer,args=(peer,),daemon=True).start()
    def answer(self,peer):
        with peer:
            peer.settimeout(1)
            raw=b""
            while not raw.endswith(b"\n"):
                item=peer.recv(1024)
                if not item:return
                raw+=item
            self.calls.append(raw)
            time.sleep(self.delay)
            try:peer.sendall(json.dumps(self.payload).encode()+b"\n")
            except OSError:pass
    def __enter__(self):
        self.thread.start()
        return self
    def __exit__(self,*args):
        self.stop.set()
        self.server.close()
        self.thread.join(2)
        self.path.unlink(missing_ok=True)

def file(path,size=0):
    path.parent.mkdir(parents=True,exist_ok=True)
    with path.open("wb") as fp:fp.truncate(size)

def state():
    return f.sql("""SELECT jsonb_build_object(
        'tasks',(SELECT jsonb_agg(to_jsonb(t) ORDER BY id) FROM tasks t),
        'legacy',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM dubbing_jobs j),
        'native',(SELECT jsonb_agg(to_jsonb(j) ORDER BY id) FROM vr2_jobs j),
        'settings',(SELECT jsonb_agg(to_jsonb(s) ORDER BY key) FROM app_settings s))::text""")

def paired(ports,**expected):
    native=compare(ports,NATIVE,AUTH)
    assert native[0]==native[1] and native[0].status==200, native
    for key,value in expected.items():assert native[0].body[key]==value,(key,native)
    exact(ports,SUMMARY,json_response(200,{"native":native[0].body,"worker":{"state":"active","available":True}}),AUTH)
    return native[0].body

def main():
    old=f.env_for
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-youdub-status-") as directory:
            root=Path(directory)
            runtime=root/"runtime"; runtime.mkdir()
            model=root/"vox"; moss=root/"moss"; codec=root/"codec"
            config=runtime/"videoroll-control.json"
            sock=runtime/"voxcpm-resident.sock"
            f.env_for=lambda r,d:dict(old(r,d),VIDEOROLL_V2_YOUDUB_RUNTIME=str(runtime),
                VOXCPM_MODEL_DIR=str(model),MOSS_TTS_MODEL_DIR=str(moss),
                MOSS_TTS_CODEC_DIR=str(codec),VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL="1")
            instances=[]
            try:
                for binary in (f.RUST,f.C):instances.append(f.start(binary,root,db))
                ports=[x[2] for x in instances]
                before=state()
                for path in (NATIVE,SUMMARY):exact(ports,path,json_response(401,{"detail":"not authorized"}))
                paired(ports,installed=False,enabled=False,active_jobs=0,gpu_loaded=False,tts_provider="voxcpm2")
                for value in (b"{not json",b"null",b"[]",b'{"tts_provider":null}'):
                    config.write_bytes(value)
                    paired(ports,installed=False,tts_provider="voxcpm2")
                config.write_text('{"enabled":false,"enabled":true,"tts_provider":"unknown","tts_provider":"voxcpm2"}')
                paired(ports,enabled=True,tts_provider="voxcpm2")
                # Defensive C bounds: don't report fictitious disabled state for an
                # oversized file or block on a FIFO. Do not probe Rust FIFO.
                config.write_bytes(b" "* (256*1024+1))
                assert request(ports[1],NATIVE,AUTH).status==500
                config.unlink()
                os.mkfifo(config)
                assert request(ports[1],NATIVE,AUTH).status==500
                config.unlink()
                config.write_text('{"enabled":true,"resident":true}')
                paired(ports,installed=False,enabled=True,resident=True,gpu_loaded=False)
                file(runtime/"backend/app/pipeline.py")
                file(runtime/"submodule/demucs/demucs/api.py")
                file(runtime/"venv/bin/python")
                file(model/"model.safetensors",1_000_000_000)
                file(model/"audiovae.pth")
                paired(ports,installed=False)
                file(model/"model.safetensors",1_000_000_001)
                config.write_text('{"enabled":true,"resident":false,"tts_batch_size":5,"moss_batch_size":99,"moss_idle_seconds":14,"tts_auto_batch":false}')
                paired(ports,installed=True,enabled=True,resident=False,accepting_jobs=True,gpu_loaded=False,tts_batch_size=5,moss_batch_size=16,moss_idle_seconds=60,tts_auto_batch=False,parallel_phases=True)
                config.write_text('{"enabled":true,"resident":true}')
                for answer,expected in [
                    ({"result":{"provider":"voxcpm2","gpu_loaded":True}},{"gpu_loaded":True,"resident_provider":"voxcpm2"}),
                    ({"result":{"provider":"moss-tts","gpu_loaded":True}},{"gpu_loaded":False,"resident_provider":"moss-tts"}),
                    ({"result":{"provider":"voxcpm2","idle_released":True}},{"gpu_loaded":False,"resident_idle_released":True}),
                    ({"result":None},{"gpu_loaded":False,"resident_provider":None}),
                ]:
                    with Resident(sock,answer) as mock:
                        paired(ports,**expected)
                        assert mock.calls==[b'{"command":"ping"}\n']*4
                for filename in ("config.json","chat_template.jinja","model.safetensors.index.json"):file(moss/filename)
                for filename in ("config.json","model.safetensors.index.json"):file(codec/filename)
                for i in range(1,5):file(moss/f"model-{i:05}-of-00004.safetensors",1_000_000_001)
                for i in range(1,3):file(codec/f"model-{i:05}-of-00002.safetensors",1_000_000_001)
                config.write_text('{"enabled":true,"resident":true,"tts_provider":"moss-tts","moss_idle_seconds":600}')
                with Resident(sock,{"result":{"provider":"moss-tts","idle_released":True}}):
                    paired(ports,installed=True,moss_installed=True,resident_idle_released=True,moss_idle_seconds=600)
                config.write_text('{"tts_provider":"unknown","enabled":true,"resident":false}')
                paired(ports,installed=False,tts_provider="unknown",moss_installed=True)
                task,flow,legacy,native=[str(uuid4()) for _ in range(4)]
                f.sql(f"INSERT INTO tasks(id,source_type,source_url,source_license,status) VALUES('{task}','youtube','https://youtu.be/mockfixture','authorized','downloaded');"
                      f"INSERT INTO dubbing_jobs(id,task_id,status,request_json) VALUES('{legacy}','{task}','queued','{{\"model_path\":\"youdub:voxcpm2\"}}');"
                      f"INSERT INTO vr2_workflows(id,task_id,generation,current_stage,state) VALUES('{flow}','{task}',1,'dubbing','paused');"
                      f"INSERT INTO vr2_jobs(id,workflow_id,task_id,stage,generation,operation_key,state) VALUES('{native}','{flow}','{task}','dubbing',1,'fixture:{native}','pending')")
                config.write_text('{"enabled":true,"resident":true}')
                busy_state=state()
                with Resident(sock,{"result":{"provider":"voxcpm2","gpu_loaded":True}}) as mock:
                    paired(ports,active_jobs=2,busy=True,gpu_loaded=None,resident_provider=None)
                    assert not mock.calls
                assert state()==busy_state
                f.sql(f"DELETE FROM vr2_jobs WHERE id='{native}';DELETE FROM vr2_workflows WHERE id='{flow}';DELETE FROM dubbing_jobs WHERE id='{legacy}';DELETE FROM tasks WHERE id='{task}'")
                assert state()==before
                with Resident(sock,{"result":{"provider":"voxcpm2","gpu_loaded":True}},delay=.8) as mock:
                    c=ports[1]
                    with ThreadPoolExecutor(max_workers=2) as pool:
                        pending=[pool.submit(request,c,NATIVE,AUTH) for _ in range(2)]
                        until=time.monotonic()+.25
                        while len(mock.calls)<2 and time.monotonic()<until:time.sleep(.005)
                        assert len(mock.calls)==2 and not any(p.done() for p in pending)
                        assert request(c,"/health").status==200
                        assert request(c,SUMMARY,AUTH)==json_response(503,{"detail":"dubbing status service busy"})
                        for p in pending:assert p.result().body["gpu_loaded"] is False
                print("PASS native YouDub/MOSS status, mock Unix ping, model/control defaults, active counts, auth, bounded concurrency and no DB mutation",flush=True)
            finally:
                for i in reversed(instances):f.stop(i)
            # Index-Echo branch explicitly unsupported; no real systemctl or health probe.
            f.env_for=lambda r,d:dict(old(r,d),VIDEOROLL_V2_DUBBING_BACKEND="index-echo")
            c=f.start(f.C,root,db)
            try:
                for path in (NATIVE,SUMMARY):
                    assert request(c[2],path,AUTH)==json_response(501,{"detail":"C Index-Echo service status is not migrated yet"})
            finally:f.stop(c)
    finally:
        f.env_for=old
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":main()
