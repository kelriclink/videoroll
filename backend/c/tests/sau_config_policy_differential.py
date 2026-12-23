#!/usr/bin/env python3
"""Compile exact pure Rust source excerpts as an offline oracle.
No app runtime, credentials, calls, DB or filesystem config. Temporary
compiler output only. Tests the C helper deliberately unlinked from server.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import sys

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_sau_config_policy_test"
CHECK=(REPO/"rust/src/sau_check_native_v1.rs").read_text()
LOGIN=(REPO/"rust/src/sau_login_native_v1.rs").read_text()
# Exact function bodies; only minimal dependencies and test runner supplied.
NAME=CHECK[CHECK.index("pub(crate) fn name("):CHECK.index("fn canonical(")]
URL=LOGIN[LOGIN.index("const BROWSER_URL:"):LOGIN.index("#[derive(Deserialize)]")]
CONFIG=LOGIN[LOGIN.index("pub(crate) struct LoginConfig"):LOGIN.index("pub(crate) async fn lock_name")]
ORACLE=r'''
use std::time::Duration;
enum AppError { Invalid(String) }
type AppResult<T> = Result<T,AppError>;
''' + URL + NAME + CONFIG + r'''
fn main() {
    let args:Vec<String> = std::env::args().collect();
    if args[1]=="name"{
        match name(&args[2]) {
            Ok(n)=>print!("OK\n{}",n),
            Err(AppError::Invalid(x))=>print!("ERR\n{}",x)
        }
        return;
    }
    for (key,value) in ["SOCIAL_LOGIN_TIMEOUT_SECONDS","SOCIAL_LOGIN_DISPLAY","SOCIAL_LOGIN_BROWSER_URL"].iter().zip(&args[2..]) {
        if value=="N"{std::env::remove_var(key);}
        else {std::env::set_var(key,&value[1..]);}
    }
    match LoginConfig::from_env() {
        Ok(cfg)=>print!("OK\n{:.9}\n{}\n{}",cfg.timeout.as_secs_f64(),cfg.display,cfg.browser_url),
        Err(AppError::Invalid(x))=>print!("ERR\n{}",x)
    }
}
'''

def call(bin,args):
    return subprocess.check_output([str(bin),*args],env={"PATH":os.environ["PATH"]},text=True)

def optional(v):return "N" if v is None else "V"+v

def main():
    names=[""," ","a","Z9","A._-","A.B_c-9","-ab","_a",".a","a b","a/b","a\\b","a:b","a@b","a\tB","\u200bA","\u0085A\u3000","\u00a0A\u2028","\x1cA","中文","A中","é","A"*64,"A"*65," "*100+"a"+" "*100]
    names += [space+"Test9"+space for space in ("\u0009","\u000a","\u000b","\u000c","\u000d","\u0020","\u0085","\u00a0","\u1680","\u2000","\u2007","\u200a","\u2028","\u2029","\u202f","\u205f","\u3000","\u200b","\ufeff")]
    timeouts=[None,"","0","1","3600","3600.000000001","0.9999999999","1.25","900"," 2","2 ","2\n","1e2","+1.2","-.5",".5","1.","1e+3","1e","1e9999","1e-9999","0x1p4","1_000","1,2","nan","NaN","+NaN","-NaN","inf","Inf","-inf","+INF","infinity","Infinity","nan(3)","1e-7","3600e0","36e2","42.123456789","42.1234567894"]
    displays=[None,"",":99","display:0","\u3000","中","a\t","\u0085","\x7f","a\n","\u200b"]
    urls=[None,"","/social-login/","/social-login/vnc.html?synthetic=1","/social-login//fake","/social-login/中文","/social-login/../x","https://local.invalid/social-login/x","/social-login","/social-login/\\x","/social-login/\x7f","/social-login/\n","/social-login/\u0085","/SOCIAL-login/a","/social-login/\u200b"]
    configs=[(x,None,None) for x in timeouts]+[(None,x,None) for x in displays]+[(None,None,x) for x in urls]+[("NaN","", ""),("invalid",":1","/social-login/f"),("1.1","中","/social-login/中文")]
    with tempfile.TemporaryDirectory(prefix="vr-sau-policy-oracle-") as td:
        source=Path(td)/"oracle.rs";source.write_text(ORACLE)
        rust=Path(td)/"oracle";subprocess.run(["rustc","--edition","2021",str(source),"-o",str(rust)],check=True)
        for args in [["name",n] for n in names]+[["config",*(optional(x) for x in config)] for config in configs]:
            a,b=call(rust,args),call(C,args)
            assert a==b,(args,a,b)
    print(f"PASS {len(names)+len(configs)} exact original Rust/C pure input vectors; no DB/runtime")

if __name__=="__main__":main()
