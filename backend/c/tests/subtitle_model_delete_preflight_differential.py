#!/usr/bin/env python3
"""Actual Rust/C model delete gate/name preflight. No enabled valid Rust delete."""
import hashlib,json,pathlib,subprocess,tempfile
import source_recovery_differential as f
import subtitle_dictionary_differential as read
from subtitle_knowledge_validate_differential import snapshot

def main():
    instances=[];original=f.env_for
    try:
        db=f.initialize()
        with tempfile.TemporaryDirectory(prefix="vr-model-delete-preflight-") as tmp:
            root=pathlib.Path(tmp)
            whisper=root/"whisper-canary-root";embedding=root/"embedding-canary-root"
            for base in (whisper,embedding):
                (base/"canary").mkdir(parents=True)
                (base/"canary"/"marker").write_bytes(b"synthetic invariant model canary")
                (base/"canary"/"subdir").mkdir()
                (base/"canary"/"subdir"/"marker2").write_bytes(b"second invariant")
            cfg={"rag_embedding_model_dir":str(embedding)}
            f.sql("INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',"+f.literal(json.dumps(cfg))+"::jsonb)")
            before=snapshot()
            def fingerprint(base):
                return [(str(p.relative_to(base)),p.is_dir(),p.stat().st_ino,
                         None if p.is_dir() else hashlib.sha256(p.read_bytes()).hexdigest())
                        for p in sorted(base.rglob("*"))]
            invariants=(fingerprint(whisper),fingerprint(embedding))
            def check_canaries():
                assert (fingerprint(whisper),fingerprint(embedding))==invariants
            # Ordinary single ASCII path segments only. No encoded slash,
            # dot/dotdot traversal, percent aliases, or ingress experiments.
            invalid=["-bad","_bad",".hidden","a!b","a+b","a:b","a@b","a$b","x"*65]
            valid=["canary","missing","a","abc-_.123","x"*64]
            for gate in ("false","true"):
                f.env_for=lambda r,d:dict(original(r,d),VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=gate,
                    SUBTITLE_WHISPER_MODEL_DIR=str(whisper))
                batch=[]
                for binary in (f.RUST,f.C):batch.extend([f.start(binary,root,db),read.service(binary,root,db)])
                instances.extend(batch)
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    for is_embedding in (False,True):
                        base="/subtitle/embedding/models/" if is_embedding else "/subtitle/models/"
                        invalid_detail="invalid input: invalid model name"
                        if is_embedding:invalid_detail+=" (allowed: [A-Za-z0-9._-], max 64 chars)"
                        gate_detail="conflict: V1 "+("embedding " if is_embedding else "")+"model deletion disabled"
                        def pair(name,want):
                            path=prefix+base+name
                            # Refuse to send to original Rust unless C first
                            # proves expected safe error for source-reviewed
                            # invalid or gate-disabled input.
                            b=read.call(batch[ci][2],path,headers,"DELETE")
                            assert b==want,(gate,path,b,want)
                            a=read.call(batch[ri][2],path,headers,"DELETE")
                            assert a==b,(gate,path,a,b)
                            check_canaries()
                        for name in invalid:
                            want=(409,{"detail":gate_detail}) if gate=="false" and is_embedding else (400,{"detail":invalid_detail})
                            pair(name,want)
                        for name in valid:
                            if gate=="false":pair(name,(409,{"detail":gate_detail}))
                            else:
                                b=read.call(batch[ci][2],prefix+base+name,headers,"DELETE")
                                assert b==(501,{"detail":"model deletion execution is not migrated"}),(name,b)
                                check_canaries()
                        for idx in (ri,ci):
                            assert read.call(batch[idx][2],prefix+base+invalid[0],{},"DELETE")[0]==401
                        assert snapshot()==before
                        print("PASS",gate,prefix,"embedding" if is_embedding else "whisper",
                              len(invalid),"exact invalid/gate errors",len(valid),"gate/C-only holds, immutable private canaries/DB",flush=True)
                        assert read.call(batch[3][2],base+invalid[0],{"x-videoroll-internal-token":"bad"},"DELETE")[0]==403
                for i in reversed(batch):f.stop(i);instances.remove(i)
    finally:
        for i in reversed(instances):f.stop(i)
        if f.created:subprocess.run(["docker","rm","-f","-v",f.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
