#!/usr/bin/env python3
"""PG jsonb NUL rejection plus exact original Rust pure root selection."""
import json,os,pathlib,subprocess,tempfile
import source_recovery_differential as fixture
CORE=fixture.C.parent/"vr_embedding_root_select_test"
def main():
    try:
        with tempfile.TemporaryDirectory(prefix="vr-embedding-nul-") as tmp:
            root=pathlib.Path(tmp);base=root/"configured";base.mkdir();override=root/"override";override.mkdir()
            (base/"canary").write_bytes(b"untouched")
            source=(fixture.ROOT/"rust/src/subtitle_embedding_v1.rs").read_text()
            directory=source[source.index("fn directory("):source.index("async fn config(")]
            p=root/"oracle";p.mkdir();(p/"src").mkdir()
            (p/"Cargo.toml").write_text('[package]\nname="vr-embedding-root-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
            (p/"src/main.rs").write_text('use serde_json::Value;use std::path::PathBuf;\n'+directory+'''fn main(){let a:Vec<_>=std::env::args().collect();let c:Value=serde_json::from_str(&a[1]).unwrap();let r:Value=serde_json::from_str(&a[2]).unwrap();let p=directory(&c,r.get("model_dir").and_then(Value::as_str));let s=p.to_str().unwrap();
if s.contains('\\0'){assert!(!p.exists());println!("[]");}else{println!("{}",s);}}''')
            subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target")),check=True,timeout=180)
            rust=p/"target/debug/vr-embedding-root-oracle"
            cases=[
              ({"rag_embedding_model_dir":str(base)+"\0suffix"},{}),
              ({"rag_embedding_model_dir":str(base)+"\0suffix"},{"model_dir":None}),
              ({"rag_embedding_model_dir":str(base)+"\0suffix"},{"model_dir":"　 "}),
              ({"rag_embedding_model_dir":str(base)+"\0suffix"},{"model_dir":str(override)}),
              ({"rag_embedding_model_dir":str(base)},{"model_dir":str(override)+"\0suffix"}),
              ({"rag_embedding_model_dir":str(base)},{}),({},{}),({"rag_embedding_model_dir":"　"},{})
            ]
            for cfg,req in cases:
                args=[json.dumps(cfg,ensure_ascii=False),json.dumps(req,ensure_ascii=False)]
                a=subprocess.check_output([str(rust),*args],text=True).strip()
                b=subprocess.check_output([str(CORE),*args],text=True).strip()
                assert a==b,(cfg,req,a,b)
            assert (base/"canary").read_bytes()==b"untouched"
            print("PASS 8 actual extracted Rust directory selection cases (NUL fallback/default/null/blank and valid override)",flush=True)
            fixture.initialize()
            bad=json.dumps({"rag_embedding_model_dir":str(base)+"\0suffix"})
            cmd=["docker","exec","-i",fixture.CONTAINER,"psql","-U","postgres","-v","ON_ERROR_STOP=1","-v","VERBOSITY=verbose"]
            result=subprocess.run(cmd,input=f"INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',{fixture.literal(bad)}::jsonb);",text=True,capture_output=True)
            assert result.returncode!=0 and "22P05" in result.stderr,result.stderr
            print("PASS actual PG18 rejects saved escaped NUL jsonb (22P05); no impossible HTTP DB fixture claimed",flush=True)
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
