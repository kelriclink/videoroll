#!/usr/bin/env python3
"""Original Rust source-derived TTL decisions vs actual owned C JSON.
Only synthetic public decoded JSON; no GPU, DB, external processes or routes.
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path
import system_resource_cache_differential as legacy

# Reuse exact source-derived TTL/key oracle, change only emitted value type:
# an unavailable native query is literal null rather than a token/false.
ORACLE=legacy.ORACLE.replace(
    'println!("{} {} {}",token,n,i32::from(is_null));',
    'println!("{{\\"sample\\":{},\\"nvidia\\":{}}}",token,if is_null{"null".to_owned()}else{format!("{{\\"probe\\":{}}}",n)});'
)
assert ORACLE!=legacy.ORACLE
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else legacy.REPO/"backend/c/.deps/cmake-debug/vr_system_resource_owned_nvidia_test"
def main():
    subprocess.run([str(C)],check=True,timeout=30)
    with tempfile.TemporaryDirectory(prefix="vr-resource-owned-nvidia-oracle-") as td:
        src=Path(td)/"oracle.rs";src.write_text(ORACLE);rust=Path(td)/"oracle"
        subprocess.run(["rustc","--edition","2021",str(src),"-o",str(rust)],check=True)
        expected=[json.loads(line) for line in subprocess.check_output([str(rust)],timeout=10).splitlines()]
        actual=[json.loads(line) for line in subprocess.check_output([str(C),"sequence"],timeout=20).splitlines()]
        assert len(expected)==15 and actual==expected,(actual,expected)
    print("PASS 15 exact original Rust TTL/key/null decisions with actual owned public JSON values")
if __name__=="__main__":main()
