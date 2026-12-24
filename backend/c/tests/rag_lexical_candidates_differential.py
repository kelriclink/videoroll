#!/usr/bin/env python3
"""Exact synthetic RAG lexical candidates vs original Rust source."""
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT=Path(__file__).resolve().parents[3]
C=ROOT/"backend/c/.deps/cmake-debug/vr_rag_lexical_candidates_fixture"
SRC=(ROOT/"rust/src/rag_original_v1.rs").read_text()
SOURCE=SRC[SRC.index("fn normalize("):SRC.index("#[derive(FromRow)]")]
RUST=r'''
use std::{collections::HashSet,io::{self,BufRead}};
use serde_json::{Value,json};
'''+SOURCE+r'''
fn main(){
 for line in io::stdin().lock().lines(){
    let raw:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let result=if let Some(s)=raw.as_str(){json!({"ok":true,"candidates":candidates(s)})}
        else{json!({"ok":false})};
    println!("{}",result);
 }
}
'''


def cases():
    yield ""
    yield "The electronic circuit uses an RTX-4070 and 电路测试"
    yield "FPGA GPU AI C++ C# HTTP/2 GPIO_PIN I2C SPI UART CAN USB-C 5V RISC-V U2"
    yield "A B X AA AI AB ab aB ABC_ A- B_ U2 X# C+ 123ABC .ABC: 'XYZ' ':'"
    yield "THE a An and or of to in is it this that for with on at are was be as by we you I they he she from but not"
    yield "fast and stable the electronic circuit and PCB of power in supply"
    yield ".:'ABC__DEF-ghi/a:b:'.; foo?! bar, 'hello-world' p: a/b-c__D"
    yield "foo\0bar\r\nB_2\u0085C_3\u202fD E😀F éCPU naïve中英Ω"
    yield "单 字 中文测试 甲乙丙丁 𠀀𠀁 㐀㐁 龿鿀 \u9fff\ua000 \u3100"
    yield "ABC ABC abc ABC-DEF ABC_DEF abc def foo bar foo BAR"
    yield "微控制器 Raspberry Pi GPIO 引脚复用 UART 连接 USB 转串口"
    yield " ".join(f"Token{i:03d}" for i in range(520))
    yield " ".join(("the" if i%3 else f"A{i}") for i in range(900))
    yield " ".join(("the" if i%2 else f"Z{i}") for i in range(250))+" end phrase"
    yield "😀"*2999+"ABC"
    yield "😀"*2998+"ABC"
    yield "😀"*3000+" AFTER 电路"
    yield " "*2998+"电路"+"测试"
    yield " "*2999+"电路"
    yield " ".join(chr(0x4e00+i)+"字" for i in range(70))
    yield "".join(chr(0x4e00+i) for i in range(80))
    yield " ".join("".join(chr(0x4e00+i*33+j) for j in range(32)) for i in range(45))
    yield "汉"*3000+"XYZ"
    yield ("A"+"-"*2998+"Z")+"TAIL"
    yield ("a_"*1500)+"tail"
    rng=random.Random(44120)
    tokens=["the","AND","an","GPU","x","AA","I2C","CAN","C++","C#","a-b","A_B","foo/bar",
            "RTX-4070","A.B","A:'b","\u3000","\u0085"," ","\n","\0","😀","中","电路","㐀㐁",
            "测试",":","'","..",",",";","?","!","\u200b","é","Ω","🧰","𠀀"]
    for _ in range(180):
        yield "".join(rng.choice(tokens) for _ in range(rng.randrange(0,160)))


def run(binary,fixtures):
    raw=("".join(json.dumps(s,ensure_ascii=False)+"\n" for s in fixtures)).encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=raw).splitlines()]


def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    fixtures=list(cases())
    with tempfile.TemporaryDirectory(prefix="vr-rag-lexical-oracle-") as tmp:
        src=Path(tmp)/"main.rs";rust=Path(tmp)/"oracle";src.write_text(RUST)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
                        f"--extern=serde_json={lib}","-o",str(rust)],check=True)
        want,got=run(rust,fixtures),run(C,fixtures)
        assert len(want)==len(got)==len(fixtures)
        for i,(a,b) in enumerate(zip(want,got)):
            assert a==b,(i,fixtures[i][:240],a,b)
            values=b["candidates"]
            assert b["ok"] and len(values)<=600 and len(values)==len(set(values))
        assert {"electronic circuit","rtx 4070","电路"}<=set(got[1]["candidates"])
        assert "the" not in got[1]["candidates"]
        assert any(len(r["candidates"])==600 for r in got)
    held=["x"*(1024*1024+1),None,{"text":"synthetic"}]
    assert run(C,held)==[{"ok":False}]*len(held)
    assert json.loads(subprocess.check_output([str(C)],input=b'"\xff"\n'))=={"ok":False}
    print(f"PASS {len(fixtures)} exact source-extracted Rust/C lexical candidate vectors + 4 conservative bounds/shape/UTF8 holds; no model/DB")


if __name__=="__main__":
    main()
