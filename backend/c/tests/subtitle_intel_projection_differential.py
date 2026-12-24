#!/usr/bin/env python3
"""Synthetic configured Intel DTO; original post-read/invoke branch source.
No device, filesystem metadata, process invocation, IPC, live API or DB.
Rust compilation and fixture stdin are the only test infrastructure.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_subtitle_intel_projection_test"
SRC=(REPO/"rust/src/subtitle_remaining_v1.rs").read_text()
HANDLER=SRC[SRC.index("async fn intel_hardware()"):SRC.index("pub fn router()",SRC.index("async fn intel_hardware()"))]
missing=HANDLER[HANDLER.index("    if !node.exists()"):HANDLER.index("    let vendor =")].replace("!node.exists() || !sys.exists()",'!v["node"].as_bool().unwrap() || !v["sys"].as_bool().unwrap()').replace("Ok(Json(json!(","json!(").replace("})));","});")
assert "return json!(" in missing
rest=HANDLER[HANDLER.index("    let intel ="):]
rest=rest.replace("crate::local_inference::configured()",'v["outcome"]!=json!(0)')
a=rest.index("        match crate::local_inference::invoke("); b=rest.index("            Ok(v) =>",a)
rest=rest[:a]+'''        match if v["outcome"]==json!(1){Ok(v["result"].clone())}else{Err(())} {
'''+rest[b:]
rest=rest.replace("Ok(Json(json!(","json!(").replace("})))","})")
ORACLE='''use serde_json::{Value,json};
use std::io::{self,BufRead};
fn project(v:Value)->Value{
 let render_device=v["render"].as_str().unwrap().to_owned();
'''+missing+'''
 let vendor=v["vendor"].as_str().unwrap_or("").to_owned();
 let pci_id=v["pci_id"].as_str().map(|s|s.trim().to_string());
 let pci_slot=v["pci_slot"].as_str().map(str::to_owned);
 let driver=v["driver"].as_str().map(str::to_owned);
'''+rest+'''
fn main(){for line in io::stdin().lock().lines(){println!("{}",project(serde_json::from_str(&line.unwrap()).unwrap()));}}
'''
assert all(x not in ORACLE for x in ("fs::",".await","local_inference::","PathBuf","exists()"))
BASE=dict(node=True,sys=True,render="/synthetic/renderD128",vendor="0x8086",pci_id=" 0x56a0\n",pci_slot="0000:01:00.0",driver="xe",outcome=1,result={"devices":["CPU","GPU.0"]})

def cases():
    yield BASE
    for node,sys_ok in ((False,True),(True,False),(False,False)):
        for outcome in (0,1,2): yield dict(BASE,node=node,sys=sys_ok,outcome=outcome)
    for vendor in (None,"","0X8086","\u0085\u30000x8086\u2007","\u200b0x8086","0x10de","0x80860"):
        yield dict(BASE,vendor=vendor)
    for pci in (None,"","\u0085\u2003 0x1234\u202f\n","\u200b0x1234\u200b"):
        yield dict(BASE,pci_id=pci)
    yield dict(BASE,pci_slot=None,driver=None)
    yield dict(BASE,pci_slot="",driver="")
    yield dict(BASE,outcome=0)
    yield dict(BASE,outcome=2)
    yield dict(BASE,result=None)
    yield dict(BASE,result={})
    yield dict(BASE,result=["GPU"])
    for devices in (None,[],"GPU",{"name":"GPU"},False,42,[None,False,{},17,"gpu"," GPU","GPU\u0000suffix"],
                    ["GPU"],["GPUx"],["gpu.0","G","GP"],["GPU.0",{"nested":[1,"\u4e2d",None]}],
                    ["CPU","AUTO:GPU.0"],["CPU","GPU.1","GPU.1"]):
        yield dict(BASE,result={"devices":devices,"unused":"synthetic"})
    yield dict(BASE,vendor="0x10de",outcome=1,result={"devices":["GPU.7"]})
    yield dict(BASE,render="/synthetic/渲染",node=False)


def run(exe,rows):
    data="".join(json.dumps(r,ensure_ascii=False)+"\n" for r in rows).encode()
    return [json.loads(line) for line in subprocess.check_output([str(exe)],input=data,timeout=20).splitlines()]

def main():
    rows=list(cases());serde=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve();assert serde.is_file()
    with tempfile.TemporaryDirectory(prefix="vr-intel-projection-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"--extern",f"serde_json={serde}","-L",f"dependency={serde.parent}","-o",str(rust)],check=True)
        a,b=run(rust,rows),run(C,rows)
        assert len(a)==len(b)==len(rows)
        for i,(expected,actual) in enumerate(zip(a,b)): assert expected==actual and len(expected)==11,(i,rows[i],expected,actual)
    refusals=[dict(BASE,vendor="x"*4097),dict(BASE,outcome=90),dict(BASE,result={"devices":[0]*8193}),
              dict(BASE,result={"devices":["x"*65537]}),dict(BASE,render=""),dict(BASE,render="x"*4097)]
    assert run(C,refusals)==[None]*len(refusals)
    ignored=[dict(BASE,node=False,outcome=90,vendor="x"*4097,result={"devices":["x"*65537]}),
             dict(BASE,outcome=2,result={"devices":["x"*65537]})]
    assert all(x is not None for x in run(C,ignored))
    print(f"PASS {len(rows)} exact original Rust Intel DTOs, {len(refusals)} conservative caps/refusals, {len(ignored)} ignored specimens; no runtime or host access")

if __name__=="__main__":main()
