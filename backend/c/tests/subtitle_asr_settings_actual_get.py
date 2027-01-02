#!/usr/bin/env python3
"""Actual canonical GET-only ASR display differential, private synthetic PG.
No existing fixture main is invoked. No provider, model or write HTTP calls.
Only an isolated disposable database may be seeded; no host DB access.
"""
import argparse
import hashlib
import hmac
import http.client
import json
import math
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import subprocess
import tempfile
import time
from urllib.parse import quote

ROOT=Path(__file__).resolve().parents[3]
TOKEN=secrets.token_hex(32)
INTERNAL=secrets.token_hex(24)
HMAC="v1."+hmac.new(INTERNAL.encode(),b"videoroll-internal-service:v1",hashlib.sha256).hexdigest()
API_PATH="/api/v1/subtitle/asr/settings"
SERVICE_PATH="/subtitle/asr/settings"
LABEL="videoroll.asr-get-fixture"
UNKNOWN="FIXTURE_IGNORED_MARKER_812"
SQL_COUNTS=("tasks","vr2_workflows","vr2_jobs","subtitle_jobs","operation_inbox","ai_usage_events","publish_jobs")
MODE_ENV={
    "SUBTITLE_ASR_ENGINE":"faster-whisper",
    "SUBTITLE_CUDA_WHISPER_MODEL":"fixture-cuda",
    "SUBTITLE_OPENVINO_MODEL":"fixture-ov",
    "SUBTITLE_OPENVINO_NUM_BEAMS":"7",
    "SUBTITLE_OPENVINO_MAX_NEW_TOKENS":"bad",
    "SUBTITLE_OPENVINO_VAD_ENABLED":"OFF",
    "SUBTITLE_OPENVINO_VAD_THRESHOLD":"-0.0",
    "SUBTITLE_EXTERNAL_WHISPER_BATCH_SIZE":"8",
    "SUBTITLE_EXTERNAL_WHISPER_MAX_CONCURRENCY":"3",
    "SUBTITLE_EXTERNAL_WHISPER_SPEECH_PAD_MS":"0",
    "SUBTITLE_EXTERNAL_WHISPER_VAD_THRESHOLD":"0.75",
    "SUBTITLE_EXTERNAL_WHISPER_MAX_SEGMENT_SECONDS":"12"
}
REAL_FIELDS=("cuda_vad_threshold","cuda_language_detection_threshold",
             "cuda_hallucination_silence_threshold","cuda_repetition_penalty",
             "openvino_vad_threshold","external_whisper_vad_threshold",
             "external_whisper_max_segment_seconds")
def wire_equal(a,b):
    if type(a) is not type(b):return False
    if isinstance(a,list):return len(a)==len(b) and all(wire_equal(x,y) for x,y in zip(a,b))
    if isinstance(a,dict):return a.keys()==b.keys() and all(wire_equal(a[k],b[k]) for k in a)
    if isinstance(a,float) and a==b==0:return math.copysign(1,a)==math.copysign(1,b)
    return a==b
def unique_pairs(pairs):
    result={}
    for k,v in pairs:
        assert k not in result,"duplicate response key"
        result[k]=v
    return result
def literal(s):
    return "'"+s.replace("'","''")+"'"
def clean_env(root):
    return {"PATH":"/usr/sbin:/usr/bin:/sbin:/bin","HOME":str(root),"LANG":"C.UTF-8",
            "LC_ALL":"C.UTF-8","TZ":"UTC"}
def require_isolated(root):
    env=clean_env(root)
    def ip(*args):return subprocess.check_output(["ip",*args],env=env,text=True).strip()
    links=json.loads(ip("-j","link","show"))
    assert len(links)==1 and links[0]["ifname"]=="lo" and "UP" in links[0]["flags"],"private lo-only netns required"
    assert not ip("route","show") and not ip("-6","route","show"),"private netns must have no routes"
    assert os.readlink("/proc/self/ns/net")!=os.readlink("/proc/1/ns/net"),"not a distinct network namespace"
class PrivatePG:
    def __init__(self,root):
        self.root=root
        self.env=clean_env(root)
        self.nonce=secrets.token_hex(16)
        self.name="vr-asr-read-fixture-"+self.nonce
        self.password=secrets.token_hex(24)
        self.sock=root/"pg"
        self.cid=None
        self.invoked=False
    def docker(self,*argv,timeout=90,**kw):
        return subprocess.run(["docker","--host","unix:///var/run/docker.sock",*argv],
                              env=self.env,capture_output=True,timeout=timeout,**kw)
    def good(self,*argv,**kw):
        p=self.docker(*argv,**kw)
        if p.returncode!=0:raise RuntimeError("private docker operation failed: "+argv[0])
        return p.stdout.decode().strip()
    def owned(self,name):
        p=self.docker("inspect",name)
        if p.returncode!=0:
            if b"No such object" in p.stderr or b"No such container" in p.stderr:return None
            raise RuntimeError("private container inspection unavailable")
        obj=json.loads(p.stdout)[0]
        assert obj["Config"]["Labels"].get(LABEL)==self.nonce and obj["Name"]=="/"+self.name
        return obj
    def start(self):
        self.sock.mkdir(mode=0o777);os.chmod(self.sock,0o777)
        assert len(str(self.sock/".s.PGSQL.5432").encode())<105
        self.invoked=True
        self.cid=self.good("run","-d","--pull=never","--network","none","--name",self.name,
             "--label",LABEL+"="+self.nonce,"--mount",f"type=bind,source={self.sock},target=/var/run/postgresql",
             "-e","POSTGRES_PASSWORD="+self.password,"pgvector/pgvector:pg18")
        assert re.fullmatch(r"[0-9a-f]{64}",self.cid)
        obj=self.owned(self.cid)
        assert obj and obj["Id"]==self.cid
        assert obj["HostConfig"]["NetworkMode"]=="none" and not obj["HostConfig"]["PortBindings"]
        assert not obj["NetworkSettings"]["Ports"] or all(v is None for v in obj["NetworkSettings"]["Ports"].values())
        binds=[m for m in obj["Mounts"] if m["Type"]=="bind"]
        assert len(binds)==1 and binds[0]["Source"]==str(self.sock) and binds[0]["Destination"]=="/var/run/postgresql"
        # The entrypoint can expose a temporary init server before exec'ing the final postgres.
        deadline=time.monotonic()+60
        for _ in range(120):
            if time.monotonic()>=deadline:raise RuntimeError("private final PostgreSQL readiness deadline")
            pid=self.docker("exec",self.cid,"cat","/proc/1/comm",timeout=5)
            if pid.returncode==0 and pid.stdout.strip()==b"postgres" and not pid.stderr.strip():
                p=self.docker("exec",self.cid,"pg_isready","-h","/var/run/postgresql","-U","postgres",timeout=5)
                if p.returncode==0 and (self.sock/".s.PGSQL.5432").exists():break
            time.sleep(.25)
        else:raise RuntimeError("private final PostgreSQL unavailable")
        files=[ROOT/"backend/c/tests/bootstrap_legacy_for_integration.sql",*sorted((ROOT/"migrations/sql").glob("*.sql"))]
        for path in files:self.psql(path.read_bytes(),stage=path.name)
        return f"postgresql://postgres:{self.password}@localhost/postgres?host="+quote(str(self.sock),safe="")
    def psql(self,body,stage="fixture-query"):
        assert self.cid and self.owned(self.cid)
        p=self.docker("exec","-i",self.cid,"psql","-X","-U","postgres","-d","postgres","-Atq","-v","ON_ERROR_STOP=1",input=body)
        if p.returncode!=0:raise RuntimeError(f"private psql failed: stage={stage} rc={p.returncode}")
        return p.stdout.decode().strip()
    def sql(self,q):return self.psql(q.encode())
    def end(self):
        if not self.invoked:return
        obj=self.owned(self.cid or self.name)
        if obj:
            self.good("rm","-f","-v",obj["Id"])
            assert re.fullmatch(r"[0-9a-f]{64}",obj["Id"])
            gone=self.docker("ps","--all","--no-trunc","--filter","id="+obj["Id"],
                             "--format","{{.ID}}")
            assert gone.returncode==0 and not gone.stdout.strip() and not gone.stderr.strip(), \
                "owned private container absence not proven"
        print("PASS owned disposable PG cleanup",flush=True)
def snapshot(pg):
    counts=",".join("(SELECT count(*) FROM "+t+")" for t in SQL_COUNTS)
    query="SELECT jsonb_build_array((SELECT md5(COALESCE(jsonb_agg(to_jsonb(a) ORDER BY a.key)::text,'')) FROM app_settings a),"+counts+")::text;"
    return json.loads(pg.sql(query))
def seed(pg,raw):
    if raw is None:pg.sql("DELETE FROM app_settings WHERE key='subtitle.asr';")
    else:pg.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.asr',"+
        literal(raw)+"::jsonb,9) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=9;")
def get(port,path,headers):
    # Literal loopback HTTPConnection neither consults proxies nor redirects.
    assert path in ("/health",API_PATH,SERVICE_PATH)
    conn=http.client.HTTPConnection("127.0.0.1",port,timeout=10)
    try:
        conn.request("GET",path,headers=headers)
        response=conn.getresponse()
        body=response.read(1024*1024+1)
        assert len(body)<=1024*1024 and not 300<=response.status<400
        mime=response.getheader("Content-Type")
        if mime and mime.split(";",1)[0].strip().lower()=="application/json":
            value=json.loads(body,object_pairs_hook=unique_pairs,
                parse_constant=lambda x:(_ for _ in ()).throw(ValueError("non-JSON constant")))
        else:
            assert response.status!=200,"success must be JSON"
            value=body.decode("utf-8","strict")
        return response.status,mime,value
    finally:conn.close()
def stop(p):
    try:os.killpg(p.pid,signal.SIGTERM)
    except ProcessLookupError:pass
    try:p.wait(timeout=8)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid,signal.SIGKILL);p.wait(timeout=8)
def start(root,db,binary,role,tag,extra,instances):
    with socket.socket() as s:
        s.bind(("127.0.0.1",0));port=s.getsockname()[1]
    folder=root/tag;folder.mkdir()
    storage=folder/"store";storage.mkdir()
    env=dict(clean_env(folder),DATABASE_URL=db,VIDEOROLL_V2_STORAGE_ROOT=str(storage),
      VIDEOROLL_V2_BIND=f"127.0.0.1:{port}",VIDEOROLL_V2_INTERNAL_TOKEN=TOKEN,
      INTERNAL_API_SECRET=INTERNAL,VIDEOROLL_V2_YT_DLP="/bin/false",VIDEOROLL_V2_WORKERS="1",
      VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI="false",VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH="false",
      VIDEOROLL_V2_ENABLE_SAU_PUBLISH="false",VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP="false",**extra)
    trace=folder/"trace";argv=[str(binary),*role]
    with (folder/"log").open("wb") as log:
        p=subprocess.Popen(["strace","-f","-qq","-s","1024","-e","trace=execve,execveat,connect",
             "-o",str(trace),*argv],env=env,cwd=folder,stdout=log,stderr=log,start_new_session=True)
    instance=(p,port,trace,argv);instances.append(instance)
    for _ in range(120):
        if p.poll() is not None:break
        try:
            if get(port,"/health",{})[0]==200:return instance
        except (OSError,http.client.HTTPException):pass
        time.sleep(.1)
    raise RuntimeError("private traced API startup unavailable: "+tag)
def check_trace(trace,argv,sock):
    lines=trace.read_text(errors="strict").splitlines()
    execs=[line for line in lines if re.search(r"\bexecve(?:at)?\(",line)]
    prefix="execve("+json.dumps(argv[0])+", "+json.dumps(argv)+", "
    assert len(execs)==1 and prefix in execs[0] and re.search(r"=\s*0$",execs[0]),"unexpected exec trace"
    pending={}
    pg_count=0
    nscd_count=0
    def verify(text):
        nonlocal pg_count,nscd_count
        if "AF_UNIX" in text and ("sun_path="+json.dumps(str(sock/".s.PGSQL.5432"))+"}") in text:
            pg_count+=1
        elif "AF_UNIX" in text and 'sun_path="/var/run/nscd/socket"}' in text and re.search(r"=\s*-1 ENOENT\b",text):
            nscd_count+=1
        else:raise AssertionError("unexpected outbound connect in traced API")
    for line in lines:
        match=re.match(r"\s*(\d+)\s+(.*)",line)
        assert match,"unexpected trace record"
        pid,text=match.groups()
        if text.startswith("connect("):
            if "<unfinished ...>" in text:
                assert pid not in pending;pending[pid]=text.split("<unfinished ...>")[0]
            else:verify(text)
        elif text.startswith("<... connect resumed>"):
            assert pid in pending;verify(pending.pop(pid)+text[len("<... connect resumed>"):])
    assert not pending and pg_count>0,"missing completed exact private socket evidence"
    return pg_count,nscd_count
def cases():
    def j(v):return json.dumps(v,ensure_ascii=False,allow_nan=False)
    fixed=[
        ("absent",None),("null","null"),("scalar","17"),("string",j("fixture")),
        ("bool","false"),("array",j([None,12,{}])),("empty","{}"),
        ("duplicate",'{"cuda_num_beams":2,"cuda_num_beams":4}'),
        ("ignored",j({"unknown":UNKNOWN})),
        ("unicode",j({"default_language":"\u00a0fixture-语言\u3000","cuda_hotwords":"　"+"词😀"*260+"　",
                      "cuda_initial_prompt":"　"+"字😀"*505+"　"})),
        ("real",j({"cuda_repetition_penalty":1,"cuda_hallucination_silence_threshold":2,
                    "external_whisper":{"max_segment_seconds":12}})),
        ("invalid-types",j({"cuda_num_beams":"8","cuda_vad_threshold":[],"cuda_auto_batch":"false",
                        "cuda_idle_unload_seconds":True,"openvino_vad_enabled":None,
                        "external_whisper":{"speech_pad_ms":False,"batch_size":{},"max_segment_chars":[]}})),
    ]
    for i,n in enumerate((-9223372036854775808,-1,0,1,7,8,9,9223372036854775807,9223372036854775808,1.0,1.5)):
        fixed.append((f"numeric-{i}",j({"cuda_num_beams":n,"cuda_batch_size":n,
            "openvino_num_beams":n,"openvino_max_new_tokens":n,"cuda_vad_threshold":n,
            "external_whisper":{"speech_pad_ms":n,"min_silence_ms":n,"batch_size":n,"max_segment_chars":n}})))
    for i,n in enumerate((-.0,.1,.95,.99,1.0,1.5,2.0,12.0,30.0)):
        fixed.append((f"real-{i}",j({"openvino_vad_threshold":n,"cuda_hallucination_silence_threshold":n,
                  "cuda_repetition_penalty":n,"external_whisper":{"max_segment_seconds":n,"vad_threshold":n}})))
    for depth in (125,126,127,128,150):
        for key in ("unknown","cuda_num_beams"):
            fixed.append((f"depth-{depth}-{key}",'{'+j(key)+':'+("["*depth)+"null"+("]"*depth)+"}"))
    for raw in ("1e309","-1e309"):
        for key in ("unknown","cuda_vad_threshold"):
            fixed.append((f"overflow-{raw}-{key}",'{'+j(key)+':'+raw+'}'))
    return fixed
def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--fixture-netns",action="store_true",required=True)
    ap.add_argument("--rust",type=Path,required=True)
    ap.add_argument("--c",type=Path,required=True)
    args=ap.parse_args()
    rust,c=args.rust.resolve(strict=True),args.c.resolve(strict=True)
    assert rust.is_file() and c.is_file() and rust!=c
    assert rust.name=="videoroll-v2" and c.name=="videoroll-c"
    failures=[];exact=total=0;pg_conns=nscd=0
    with tempfile.TemporaryDirectory(prefix="vr-asr-read-") as temp:
        root=Path(temp);require_isolated(root)
        pg=PrivatePG(root);active=[]
        try:
            db=pg.start()
            seed(pg,None)
            base=snapshot(pg)
            assert base[1:]==[0]*len(SQL_COUNTS)
            for ei,extra in enumerate(({},MODE_ENV)):
                traces=[]
                for bi,binary in enumerate((rust,c)):
                    for si,role in enumerate((["api"],["service","subtitle-service"])):
                        traces.append(start(root,db,binary,role,f"env{ei}-bin{bi}-role{si}",extra,active))
                auth=((API_PATH,{"x-videoroll-v2-internal-token":TOKEN}),
                    (SERVICE_PATH,{"x-videoroll-internal-token":HMAC}))
                def pair(label,role,path,headers,wanted=None):
                    nonlocal exact,total
                    a=get(traces[role][1],path,headers)
                    b=get(traces[role+2][1],path,headers)
                    total+=1
                    assert UNKNOWN not in repr(a) and UNKNOWN not in repr(b)
                    assert TOKEN not in repr(a) and INTERNAL not in repr(a) and HMAC not in repr(a)
                    assert TOKEN not in repr(b) and INTERNAL not in repr(b) and HMAC not in repr(b)
                    if wanted is not None:assert a[0]==wanted,(label,"Rust expected status",a[0],wanted)
                    assert a[0] in (200,401,403,500) and b[0] in (200,401,403,500)
                    if a[0]==200:
                        assert isinstance(a[2],dict)
                        assert all(type(a[2][k]) is float for k in REAL_FIELDS)
                    if wire_equal(a,b):exact+=1
                    else:
                        # Only fixed fixture labels and differences, never body/key material.
                        akeys=set(a[2]) if isinstance(a[2],dict) else set()
                        bkeys=set(b[2]) if isinstance(b[2],dict) else set()
                        fields=sorted(k for k in akeys|bkeys if k not in akeys or k not in bkeys or not wire_equal(a[2][k],b[2][k]))
                        failures.append((label,role,a[0],b[0],a[1],b[1],fields))
                        print("DIVERGENCE",failures[-1],flush=True)
                    return a,b
                for name,raw in cases():
                    seed(pg,raw);before=snapshot(pg)
                    assert before[1:]==base[1:]
                    for si,(path,headers) in enumerate(auth):
                        pair(f"env{ei}-{name}",si,path,headers)
                    assert snapshot(pg)==before,"GET modified synthetic DB"
                seed(pg,None);before=snapshot(pg)
                pair(f"env{ei}-missing-api",0,API_PATH,{},401)
                pair(f"env{ei}-missing-service",1,SERVICE_PATH,{},401)
                pair(f"env{ei}-wrong-service",1,SERVICE_PATH,{"x-videoroll-internal-token":"fixture-invalid"},403)
                for si,(path,headers) in enumerate(auth):
                    pair(f"env{ei}-health-recovery",si,path,headers,200)
                    assert get(traces[si][1],"/health",{})[0]==200
                    assert get(traces[si+2][1],"/health",{})[0]==200
                assert snapshot(pg)==before
                for instance in reversed(traces):
                    p,port,trace,argv=instance
                    stop(p)
                    active.remove(instance)
                    pgn,nsc=check_trace(trace,argv,pg.sock)
                    pg_conns+=pgn;nscd+=nsc
                print(f"PASS env{ei} canonical fixture cleanup and exact connect trace",flush=True)
            assert snapshot(pg)==base
        finally:
            cleanup_errors=[]
            for p,port,trace,argv in reversed(active):
                try:
                    stop(p)
                    if trace.exists():check_trace(trace,argv,pg.sock)
                except Exception as exc:cleanup_errors.append(type(exc).__name__)
            try:pg.end()
            finally:
                if cleanup_errors:raise RuntimeError("private process cleanup/trace failed: "+repr(cleanup_errors))
    print(f"RESULT {exact}/{total} exact typed status/MIME/DTO pairs, {len(failures)} divergences, "
          f"{pg_conns} exact private PG socket connects, {nscd} failed nscd checks",flush=True)
    if failures:raise SystemExit(2)
if __name__=="__main__":main()
