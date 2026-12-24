#!/usr/bin/env python3
"""Private PG raw effective settings guard; original serde Value decode
on synthetic rows only, loader returns minimal bool profile, no telemetry.
"""
import os,secrets,subprocess,sys,tempfile
from pathlib import Path
os.environ.setdefault("VIDEOROLL_RUST_TEST_BINARY","/bin/false") # no server launched
import source_recovery_differential as fixture
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_system_resource_settings_test"
ORACLE=r'''
use std::io::Read;
fn main(){
 let mut raw=String::new();std::io::stdin().read_to_string(&mut raw).unwrap();
 // Original settings::effective missing-row default and sample key boolean,
 // same serde_json::Value decoder as SQLx (synthetic jsonb text only).
 let value=if raw.trim().is_empty(){Ok(serde_json::json!({}))}else{serde_json::from_str::<serde_json::Value>(&raw)};
 match value{
 Ok(v)=>if v["use_intel_gpu"].as_bool()==Some(true){println!("OK {{\"use_intel_gpu\":true}}");}else{println!("OK {{}}");},
 Err(_)=>println!("HOLD")
 }
}
'''
def seed(raw):
    if raw is None:fixture.sql("DELETE FROM app_settings WHERE key='subtitle.auto_profile'")
    else:fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile',"+fixture.literal(raw)+"::jsonb,7) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json")
def main():
    db=None
    try:
        db=fixture.initialize()
        marker=secrets.token_hex(16)
        fixture.sql("CREATE TABLE vr_resource_settings_fixture(marker text NOT NULL); INSERT INTO vr_resource_settings_fixture VALUES("+fixture.literal(marker)+")")
        env=dict({k:v for k,v in os.environ.items() if not k.startswith("PG")},VR_RESOURCE_SETTINGS_TEST_DSN=db,VR_RESOURCE_SETTINGS_TEST_MARKER=marker,
                 VR_RESOURCE_SETTINGS_TEST_NETNS=os.readlink("/proc/self/ns/net"))
        denied=subprocess.run([str(C),db,"read"],env={},capture_output=True)
        assert denied.returncode==2
        denied=subprocess.run([str(C),db,"read"],env=dict(env,PGHOSTADDR="127.0.0.1"),capture_output=True)
        assert denied.returncode==2
        serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
        with tempfile.TemporaryDirectory(prefix="vr-resource-settings-oracle-") as td:
            source=Path(td)/"oracle.rs";source.write_text(ORACLE);rust=Path(td)/"oracle"
            subprocess.run(["rustc","--edition","2021",str(source),"--extern",f"serde_json={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
            cases=[
                None,"null","[]","{}",'"true"',"true","123",
                '{"use_intel_gpu":true}', '{"use_intel_gpu":false}', '{"use_intel_gpu":"true"}',
                '{"use_intel_gpu":1}', '{"use_intel_gpu":null}', '{"use_intel_gpu":[]}',
                '{"use_intel_gpu":true,"secret":"synthetic-not-returned","字":"😀"}',
                '{"use_intel_gpu":false,"use_intel_gpu":true}',
                '{"use_intel_gpu":true,"ignored":1e309}',
                '{"use_intel_gpu":false,"ignored":-1e309}',
                '{"use_intel_gpu":true,"ignored":1e100}',
                '{"use_intel_gpu":true,"ignored":184467440737095516160}',
                '{"use_intel_gpu":true,"ignored":'+'['*126+'0'+']'*126+'}',
                '{"use_intel_gpu":true,"ignored":'+'['*127+'0'+']'*127+'}',
            ]
            for i,raw in enumerate(cases):
                seed(raw);stored=fixture.sql("SELECT value_json::text FROM app_settings WHERE key='subtitle.auto_profile'")
                actual=subprocess.check_output([str(C),db,"read"],env=env,text=True,timeout=10).strip()
                expected=subprocess.check_output([str(rust)],input=stored,text=True,timeout=5).strip()
                assert actual==expected,(i,actual,expected)
                assert "synthetic-not-returned" not in actual
                assert fixture.sql("SELECT value_json::text FROM app_settings WHERE key='subtitle.auto_profile'")==stored
            # Conservative finite/decimal proof and byte/node caps. These
            # values can decode in original; do not claim broad parity.
            seed('{"use_intel_gpu":true,"ignored":1e150}')
            stored=fixture.sql("SELECT value_json::text FROM app_settings WHERE key='subtitle.auto_profile'")
            assert subprocess.check_output([str(rust)],input=stored,text=True).strip().startswith("OK")
            assert subprocess.check_output([str(C),db,"read"],env=env,text=True,timeout=10).strip()=="HOLD"
            fixture.sql("UPDATE app_settings SET value_json=jsonb_build_object('use_intel_gpu',true,'ignored',repeat('x',1048576)) WHERE key='subtitle.auto_profile'")
            assert subprocess.check_output([str(C),db,"read"],env=env,text=True,timeout=10).strip()=="HOLD"
            fixture.sql("UPDATE app_settings SET value_json=jsonb_build_object('use_intel_gpu',true,'ignored',(SELECT jsonb_agg(0) FROM generate_series(1,32769))) WHERE key='subtitle.auto_profile'")
            assert subprocess.check_output([str(C),db,"read"],env=env,text=True,timeout=10).strip()=="HOLD"
            print(f"PASS {len(cases)} actual PG synthetic full Value original serde checks / minimal C bool, three conservative caps, no raw settings from loader",flush=True)
        subprocess.run([str(C),db,"cache"],env=env,check=True,timeout=20)
    finally:
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
