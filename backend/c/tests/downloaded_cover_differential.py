#!/usr/bin/env python3
"""Real Rust/C recovery Worker cover differential, with a local non-forwarding HTTP proxy."""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import threading
import time
from urllib.parse import urlsplit
from uuid import uuid4
import zlib

import downloaded_metadata_differential as m
import source_recovery_differential as f

HOST="http://i.ytimg.com"

def png(color):
    def chunk(kind,data):
        return struct.pack(">I",len(data))+kind+data+struct.pack(">I",zlib.crc32(kind+data))
    return (b"\x89PNG\r\n\x1a\n"+chunk(b"IHDR",struct.pack(">IIBBBBB",160,90,8,2,0,0,0))
            +chunk(b"IDAT",zlib.compress((b"\0"+bytes(color)*160)*90))+chunk(b"IEND",b""))

class Proxy(BaseHTTPRequestHandler):
    calls=[]
    ready=threading.Event()
    release=threading.Event()
    def log_message(self,*_): pass
    def do_GET(self):
        url=urlsplit(self.path)
        assert url.hostname=="i.ytimg.com",self.path
        self.calls.append((url.path,self.headers.get("User-Agent")))
        path=url.path
        if path=="/hold":
            self.ready.set()
            assert self.release.wait(15)
        if path=="/redirect" or path=="/unsafe" or path.startswith("/loop"):
            self.send_response(302)
            location= "/blue" if path=="/redirect" else "http://127.0.0.1/forbidden" if path=="/unsafe" else "/loop"
            self.send_header("Location",location);self.end_headers()
            return
        if path=="/missing":
            self.send_response(404);self.end_headers();return
        body=png((0,0,255)) if path in ("/blue","/hold") else png((255,0,0))
        if path=="/bad": body=b"not an image"
        if path=="/large": body=b"x"*(1024*1024+1)
        self.send_response(200)
        self.send_header("Content-Type","image/png")
        # /large deliberately omits Content-Length (streaming limit).
        if path!="/large": self.send_header("Content-Length",str(len(body)))
        self.end_headers()
        try: self.wfile.write(body)
        except (BrokenPipeError,ConnectionResetError): pass

def assets(task):
    return json.loads(f.sql(f"""SELECT COALESCE(jsonb_agg(jsonb_build_object(
        'key',a.storage_key,'sha',a.sha256,'size',a.size_bytes,
        'object',(SELECT jsonb_build_object('sha',checksum_sha256,'size',size_bytes,'state',state)
                  FROM storage_objects WHERE storage_key=a.storage_key),
        'refs',(SELECT count(*) FROM storage_object_refs WHERE owner_type='task' AND owner_id=a.task_id
                AND role='cover_image' AND storage_key=a.storage_key))
        ORDER BY a.created_at,a.id),'[]'::jsonb)
        FROM assets a WHERE a.task_id='{task}' AND kind='cover_image'"""))

def seed_cover(root,task,source):
    key=f"final/{task}/old.jpg"
    path=root/key;path.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(source,path)
    data=path.read_bytes();sha=hashlib.sha256(data).hexdigest()
    f.sql(f"""INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until)
        VALUES('{key}','{sha}',{len(data)},'live',now()+interval '2 days');
        INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) VALUES('{key}','task','{task}','cover_image');
        INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes)
        VALUES('{uuid4()}','{task}','cover_image','{key}','{sha}',{len(data)})""")
    return assets(task)[0]

def verify_cover(root,task,old,expected):
    rows=assets(task)
    assert rows and rows[0]==old,rows
    assert len(rows)==(2 if expected else 1),rows
    directory=root/f"final/{task}"
    assert sorted(p.name for p in directory.iterdir())==sorted(Path(a["key"]).name for a in rows)
    if expected:
        new=rows[-1];data=(root/new["key"]).read_bytes();sha=hashlib.sha256(data).hexdigest()
        assert re.fullmatch(rf"final/{task}/cover_youtube_{sha[:16]}_[0-9a-f]{{12}}\.jpg",new["key"]),new
        assert new["sha"]==sha and new["size"]==len(data)
        assert new["object"]=={"sha":sha,"size":len(data),"state":"live"} and new["refs"]==1
        dimensions=subprocess.check_output(["ffprobe","-v","error","-select_streams","v:0","-show_entries",
            "stream=width,height","-of","csv=p=0",str(root/new["key"])],text=True).strip()
        assert dimensions=="1146,717",dimensions
        assert data==expected,(sha,hashlib.sha256(expected).hexdigest())
        return sha,len(data)
    return None

def main():
    proxy=ThreadingHTTPServer(("127.0.0.1",0),Proxy)
    thread=threading.Thread(target=proxy.serve_forever,daemon=True);thread.start()
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="videoroll-cover-") as tmp:
            root=Path(tmp);instances=[]
            try:
                for binary in (f.RUST,f.C): instances.append(f.start(binary,root,db))
                port_r,port_c=(i[2] for i in instances)
                sample=root/"good.mp4";wrong=root/"wrong.mp4"
                for path,color in ((sample,"blue"),(wrong,"red")):
                    subprocess.run(["ffmpeg","-hide_banner","-nostdin","-loglevel","error","-f","lavfi","-i",
                        f"color=c={color}:s=160x90:r=10","-t","1","-c:v","libx264","-threads","1",
                        "-pix_fmt","yuv420p","-y",str(path)],check=True)
                sha=hashlib.sha256(sample.read_bytes()).hexdigest()
                (root/"metadata-ytdlp.py").write_text(m.FAKE);(root/"metadata-ytdlp.py").chmod(0o700)
                (root/"info.json").write_text(json.dumps(m.INFO))
                (root/"wrong.json").write_text(json.dumps(m.WRONG))
                for color,rgb in (("blue",(0,0,255)),("red",(255,0,0))):
                    inp=root/f"{color}.png";inp.write_bytes(png(rgb))
                    subprocess.run(["ffmpeg","-nostdin","-y","-loglevel","error","-i",str(inp),"-vf",
                       "scale=1146:717:force_original_aspect_ratio=increase,crop=1146:717",
                       "-frames:v","1","-q:v","2",str(root/f"{color}.jpg")],check=True)
                settings=json.dumps({"cookies_enabled":False,"parallel_download_enabled":False,"proxy":
                                     f"http://127.0.0.1:{proxy.server_port}"})
                f.sql(f"INSERT INTO app_settings(key,value_json) VALUES('youtube.settings','{settings}')"
                      " ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json")
                cases=[
                    ("selection",{"thumbnail":HOST+"/red","thumbnails":[
                      {"url":HOST+"/red","width":"100","height":10},
                      {"src":" "+HOST+"/blue ","width":"100","height":"10","preference":"1"},
                      {"url":HOST+"/red","width":101,"height":10}]},["/blue"],"blue",False,False,False),
                    ("fallback",{"thumbnail":" "+HOST+"/blue "},["/blue"],"blue",False,False,False),
                    ("recovered sidecar",{"thumbnail":HOST+"/blue"},["/blue"],"blue",False,False,False),
                    ("redirect",{"thumbnail":HOST+"/redirect"},["/redirect","/blue"],"blue",False,False,False),
                    ("unsafe redirect",{"thumbnail":HOST+"/unsafe"},["/unsafe"],None,False,False,False),
                    ("disallowed highest",{"thumbnail":HOST+"/blue","thumbnails":[
                     {"url":"http://ytimg.com.invalid/forbidden","width":100,"height":100}]},[],None,False,False,False),
                    ("redirect limit",{"thumbnail":HOST+"/loop"},["/loop"]*6,None,False,False,False),
                    ("HTTP error",{"thumbnail":HOST+"/missing"},["/missing"],None,False,False,False),
                    ("oversize",{"thumbnail":HOST+"/large"},["/large"],None,False,False,False),
                    ("invalid image",{"thumbnail":HOST+"/bad"},["/bad"],None,False,False,False),
                    ("dedup",{"thumbnail":HOST+"/blue"},["/blue"],None,True,False,False),
                    ("existing raw",{"thumbnail":HOST+"/blue"},[],None,False,True,False),
                    ("wrong raw",{"thumbnail":HOST+"/blue"},[],None,False,False,True),
                ]
                for label,fields,paths,new,duplicate,existing,wrong_raw in cases:
                    snapshots=[]
                    for backend,port in (("rust",port_r),("c",port_c)):
                        meta=dict(m.INFO,**fields)
                        if label=="recovered sidecar": (root/"info.json").write_text(json.dumps(meta))
                        entry=m.setup(root,db,port_c,sample,wrong,sha,backend+" "+label,
                                      None if label=="recovered sidecar" else meta,
                                      "valid" if label=="recovered sidecar" else "fail",wrong_raw,existing)
                        task=entry["case"]["task"]
                        old=seed_cover(root,task,root/("blue.jpg" if duplicate else "red.jpg"))
                        entry["env"].update(YOUTUBE_THUMBNAIL_MAX_BYTES="1",YOUTUBE_USER_AGENT="VideoRoll-cover-test")
                        before=len(Proxy.calls)
                        if backend=="rust": m.run_rust(root,entry)
                        else:
                            result=m.run_c(entry)
                            assert result.returncode==0,(label,result.stdout,result.stderr)
                        assert Proxy.calls[before:]==[(p,"VideoRoll-cover-test") for p in paths],(label,backend,Proxy.calls[before:])
                        assert m.calls(entry)==(["metadata-only"] if label=="recovered sidecar" else [])
                        state=m.settled(entry)
                        assert state["state"]==("pending" if wrong_raw else "succeeded"),(label,backend,state)
                        assert (root/entry["case"]["key"]).exists()==(not wrong_raw)
                        assert not list(root.glob(".youtube-cover-*"))
                        snapshots.append(verify_cover(root,task,old,(root/f"{new}.jpg").read_bytes() if new else None))
                        if backend=="c" and not wrong_raw:
                            assert "settled: no" in m.run_c(entry).stdout
                            assert len(assets(task))==(2 if new else 1)
                    assert snapshots[0]==snapshots[1],(label,snapshots)
                    print("PASS cover Rust/C",label,flush=True)
                entry=m.setup(root,db,port_c,sample,wrong,sha,"cover lease lost",
                              dict(m.INFO,thumbnail=HOST+"/hold"),"fail")
                task=entry["case"]["task"];old=seed_cover(root,task,root/"red.jpg")
                proc=subprocess.Popen([str(f.C),"download-recovery-run",task,entry["flow"]],
                                      env=entry["env"],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                token=str(uuid4())
                try:
                    assert Proxy.ready.wait(10),"cover request did not start"
                    f.sql(f"UPDATE vr2_jobs SET lease_token='{token}' WHERE id='{entry['job']}'")
                    Proxy.release.set()
                    out,err=proc.communicate(timeout=15)
                    assert proc.returncode!=0,(out,err)
                    assert not (root/entry["case"]["key"]).exists()
                    verify_cover(root,task,old,None)
                    assert m.metadata_assets(task)==[entry["old"]]
                    assert f.sql(f"SELECT lease_token::text FROM vr2_jobs WHERE id='{entry['job']}'")==token
                    assert not list(root.glob(".youtube-cover-*"))
                finally:
                    Proxy.release.set()
                    if proc.poll() is None: proc.kill();proc.communicate()
                print("PASS cover stale lease, raw and metadata untouched, no temporary files",flush=True)
                for change in ("pause","historical reappeared"):
                    Proxy.ready.clear();Proxy.release.clear()
                    entry=m.setup(root,db,port_c,sample,wrong,sha,"cover "+change,
                                  dict(m.INFO,thumbnail=HOST+"/hold"),"fail")
                    task=entry["case"]["task"];old=seed_cover(root,task,root/"red.jpg")
                    proc=subprocess.Popen([str(f.C),"download-recovery-run",task,entry["flow"]],
                                          env=entry["env"],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                    try:
                        assert Proxy.ready.wait(10),"cover request did not start"
                        if change=="pause":
                            f.sql("INSERT INTO app_settings(key,value_json) VALUES('workflow.global_pause','{\"paused\":true}')")
                            # Keep the response blocked: the curl callback must notice pause without waiting for it.
                            out,err=proc.communicate(timeout=12)
                            assert proc.returncode==0,(out,err)
                            state=m.settled(entry)
                            assert state["state"]=="pending" and state["attempts"]==0,state
                            assert not (root/entry["case"]["key"]).exists()
                        else:
                            raw=root/entry["case"]["key"];raw.parent.mkdir(parents=True,exist_ok=True)
                            shutil.copyfile(wrong,raw)
                            Proxy.release.set()
                            out,err=proc.communicate(timeout=15)
                            assert proc.returncode==0,(out,err)
                            assert m.settled(entry)["state"]=="pending"
                            assert raw.read_bytes()==wrong.read_bytes()
                        verify_cover(root,task,old,None)
                        assert m.metadata_assets(task)==[entry["old"]]
                        assert not list(root.glob(".youtube-cover-*"))
                    finally:
                        Proxy.release.set()
                        if proc.poll() is None: proc.kill();proc.communicate()
                        f.sql("DELETE FROM app_settings WHERE key='workflow.global_pause'")
                    print("PASS cover "+change+" refunds or rolls back without orphan links",flush=True)
            finally:
                for instance in reversed(instances): f.stop(instance)
    finally:
        Proxy.release.set();proxy.shutdown();proxy.server_close();thread.join(timeout=3)
        if f.created: subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)

if __name__=="__main__":
    main()
