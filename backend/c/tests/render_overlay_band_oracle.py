#!/usr/bin/env python3
"""Extracted original Rust comparison for synthetic ASS overlay band planning."""
import argparse
import json
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
DRIVER = ROOT / "backend/c/.deps/cmake-debug/vr_render_event_cache_fixture"

def extracted():
    src = (ROOT / "rust/src/media/render_optimization.rs").read_text()
    core = src[src.index("use std::collections"):src.index("#[cfg(test)]")]
    assert 'requested.filter(|name| styles.contains_key(name))' in core
    assert 'band as f64 >= height as f64 * 0.85' in core
    return "use serde_json::{Value,json};\n" + core + r'''
fn run(raw:&str)->Value{
    let v:Value=match serde_json::from_str(raw){
        Ok(v)=>v,Err(_)=>return json!({"status":400,"detail":"synthetic event cache JSON invalid"})
    };
    let text=v["text"].as_str().unwrap();
    let width=v["width"].as_u64().unwrap() as u32;
    let height=v["height"].as_u64().unwrap() as u32;
    let body=prepare_overlay_band(text,width,height).map(|(script,height)|json!({"script":script,"height":height}));
    json!({"status":200,"body":body})
}
fn main(){
    use std::io::Read;
    let mut input=String::new();std::io::stdin().read_to_string(&mut input).unwrap();
    let rows:Vec<String>=serde_json::from_str(&input).unwrap();
    println!("{}",json!(rows.iter().map(|s|run(s)).collect::<Vec<_>>()));
}
'''

def style(name="Default",font="54",outline="2",align="2",margin="40",prefix="Style: "):
    return prefix + ",".join([name,"Arial",font,"&H00FFFFFF","&H000000FF","&H00000000","&H80000000",
                              "0","0","0","0","100","100","0","0","1",outline,"0",align,"10","10",margin,"1"])

def event(text="synthetic",name="Default",margin="0",prefix="Dialogue: "):
    return f"{prefix}0,0:0:1,0:0:2,{name},,0,0,{margin},,{text}"

def script(*rows,width=3840,height=600,styles=(style(),),head=None):
    if head is None:
        head = f"[Script Info]\nPlayResX: {width}\nPlayResY: {height}\n"
    return head + "[V4+ Styles]\n" + "\n".join(styles) + "\n[Events]\n" + "\n".join(rows) + "\n"

def request(text,width=3840,height=600):
    return {"op":"band","text":text,"width":width,"height":height}

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--fixture-netns",action="store_true",required=True)
    p.parse_args()
    assert len(subprocess.check_output(["ip","-o","link","show"],text=True).splitlines())==1
    assert not subprocess.check_output(["ip","route","show"],text=True).strip()
    cases=[]
    missing=object()
    def case(label,text=None,width=3840,height=600,*,raw=None,held=False,known=missing):
        if raw is None:raw=json.dumps(request(text,width,height),ensure_ascii=False,separators=(",",":"))
        cases.append((label,raw,held,known))
    d=style()
    big=style("Big","100","2","2","50")
    styles=(d,big)
    case("original positive",script(event(),height=2160),height=2160,known=192)
    case("ordinary exact geometry",script(event()),known=142)
    case("no dialogs uses min",script(),known=96)
    case("zero dimensions",script(),width=0,known=None)
    case("zero height",script(),height=0,known=None)
    case("fullframe minimum",script(height=112),height=112,known=None)
    case("just below 85 percent",script(height=113),height=113,known=96)
    case("exactly 85 percent rejects",script(event(),height=120,styles=(style(font="1",outline="0",margin="68"),)),height=120,known=None)
    case("odd estimate rounds up",script(event(),styles=(style(margin="1"),)),known=104)
    case("odd frame clamp rejects",script(event(),height=115),height=115,known=None)
    case("very large dimension u32",script(event(),height=4294967295),height=4294967295,known=192)
    case("saturating required geometry",script(event(margin="4294967295"),height=4294967295),height=4294967295,known=None)
    case("Unicode trim keys and dimensions",script(event(),head=" \u3000pLaYrEsX\u0085: +3840 \n \u0085PLAYRESY: +600\u3000\n"),known=142)
    case("malformed X then valid",script(event(),head="PlayResX: invalid\nPlayResX: 3840\nPlayResY: 600\n"),known=142)
    case("first parseable X dominates",script(event(),head="PlayResX: 10\nPlayResX: 3840\nPlayResY: 600\n"),known=None)
    case("Y match later, earlier invalid replaced",script(event(),head="PlayResX: 3840\nPlayResY: invalid\nPlayResY: 600\n"),known=142)
    case("Y match absent",script(event(),head="PlayResX: 3840\nPlayResY: 601\n"),known=None)
    case("missing Y",script(event(),head="PlayResX: 3840\n"),known=None)
    case("wrong signed dimension",script(event(),head="PlayResX: -3840\nPlayResY: 600\n"),known=None)
    case("over u32 resolution then valid",script(event(),head="PlayResX: 4294967296\nPlayResX: 3840\nPlayResY: 600\n"),known=142)
    case("Default mandatory",script(event(),styles=(big,)),known=None)
    case("Default case sensitive",script(event(),styles=(style("default"),)),known=None)
    case("wrong exact Style prefix",script(event(),styles=(style(prefix="Style:"),)),known=None)
    case("malformed style row skipped",script(event(),styles=("Style: broken",d)),known=142)
    case("invalid font style skipped",script(event(),styles=(style(font="oops"),d)),known=142)
    case("malformed nonfinite other field skips",script(event(),styles=(style(font="NaN",margin="bad"),d)),known=142)
    for v in ("NaN","nan","-NaN","+NaN","INF","Infinity","-inf","+infinity"):
        case("nonfinite style font "+v,script(event(),styles=(style(font=v),d)),known=None)
        case("nonfinite style outline "+v,script(event(),styles=(style(outline=v),d)),known=None)
    for align in ("0","4","9","4294967295"):
        case("nonbottom style aborts "+align,script(event(),styles=(style("Unused",align=align),d)),known=None)
    case("malformed alignment skip",script(event(),styles=(style(align="-1"),d)),known=142)
    case("duplicate last style wins",script(event(),styles=(d,style(font="100",margin="50"))),known=210)
    case("duplicate prior alignment aborts",script(event(),styles=(style(align="9"),d)),known=None)
    case("negative font and outline clamp",script(event(),styles=(style(font="-10",outline="-15",margin="0"),)),known=96)
    case("unknown event style fallback",script(event(name="Unlisted"),styles=styles),known=142)
    case("event margin overrides",script(event(margin="200"),styles=styles),known=302)
    case("event margin malformed aborts",script(event(margin="bad"),styles=styles),known=None)
    case("event margin overflow aborts",script(event(margin="4294967296"),styles=styles),known=None)
    case("wrong Dialogue prefix ignored",script(event(margin="bad",prefix=" dialogue: ")),known=96)
    case("fewer dialogue fields ignored",script("Dialogue: broken"),known=96)
    case("comma in text retained",script(event("one,two,three")),known=142)
    case("known reset",script(event(r"{\rBig}synthetic"),styles=styles),known=210)
    case("unknown reset suppresses known on same line",script(event(r"{\rBig}{\rUnknown}synthetic"),styles=styles),known=142)
    case("bare reset does not override previous known",script(event(r"{\rBig}{\r}synthetic"),styles=styles),known=210)
    case("last known among resets",script(event(r"{\rUnknown}{\rBig}synthetic"),styles=styles),known=210)
    case("persistent across literal upper N",script(event(r"{\rBig}one\Ntwo"),styles=styles),known=336)
    case("lower n not new logical line",script(event(r"{\rBig}one\ntwo"),styles=styles),known=210)
    case("trailing upper N yields another line",script(event(r"{\rBig}one\N"),styles=styles),known=336)
    case("empty initial line then reset",script(event(r"\N{\rBig}one"),styles=styles),known=278)
    case("reset unknown leaves persistent current",script(event(r"{\rBig}one\N{\rDefault}{\rUnknown}two"),styles=styles),known=336)
    case("explicit default on next line",script(event(r"{\rBig}one\N{\rDefault}two"),styles=styles),known=278)
    case("uppercase R ignored",script(event(r"{\RBig}synthetic"),styles=styles),known=142)
    case("unterminated reset ignored",script(event(r"{\rBig"),styles=styles),known=142)
    case("reset name ends at backslash and trims",script(event("{\\r\u3000Big\u0085\\fs50}synthetic"),styles=styles),known=210)
    case("initial large margin retained when resetting",script(event(r"{\rDefault}synthetic",name="Big"),styles=styles),known=152)
    case("Unicode and NUL style identity",script(event("{\\r大\0名}synthetic"),styles=(d,style("大\0名","100","2","2","50"))),known=210)
    for tag in (r"\pos(",r"\PoS (",r"\org"+ "\t(",r"\clip"+ "\f(",r"\iclip"+ "\r\n(",r"\move (",
                *[rf"\an{i}0" for i in range(1,10)],*[rf"\p{i}0" for i in range(1,10)]):
        case("positioned global tag "+repr(tag),script(event(),head="PlayResX: 3840\nPlayResY: 600\nComment: "+tag+"\n"),known=None)
    for tag in (r"\posX(",r"\pos"+ "\v(",r"\pos"+ "\u3000(",r"\an0",r"\p0",r"\p",r"\AN",r"\post("):
        case("not positioned "+repr(tag),script(event(tag)),known=142)
    base=script(event("合成😀\0x"))
    case("CRLF conversion",base.replace("\n","\r\n"),known=142)
    case("standalone CR preserved",base+"Comment: a\rb",known=142)
    case("no final LF",base.rstrip("\n"),known=142)
    case("multiple terminal empty lines",base+"\n\n",known=142)
    rng=random.Random(52)
    names=["Default","Big","小\0型","Other",""]
    for i in range(220):
        h=rng.choice([100,113,120,220,360,600,1080,2160,4294967295])
        font=rng.choice(["1",".5","54","33.25","100","-2","7.","+9"])
        entries=[style(font=font,outline=rng.choice([".5","2","-3","0"]),margin=str(rng.randrange(0,120)))]
        for j in range(rng.randrange(0,5)):
            entries.append(style(rng.choice(names),rng.choice(["1","33.25","80","-10","bad"]),rng.choice(["2","3.5","0"]),
                                 rng.choice(["1","2","3","9","bad"]),str(rng.randrange(0,150))))
        rows=[]
        for j in range(rng.randrange(0,7)):
            lines=[]
            for k in range(rng.randrange(1,4)):
                lines.append(rng.choice(["synthetic","合成😀\0x",r"{\rBig}x","{\\r小\0型}x",r"{\rDefault}{\rOther}x",r"{\r}x"]))
            rows.append(event(r"\N".join(lines),rng.choice(names),rng.choice(["0","100","bad","+10"])))
        s=script(*rows,height=h,styles=tuple(entries))
        if i%7==0:s=s.replace("\n","\r\n")
        if i%13==0:s=s.rstrip("\n")
        case("generated "+str(i),s,height=h)
    case("invalid JSON",raw='{"op":')
    case("style qualified decimal exponent hold",script(event(),styles=(style(font="5.4e1"),)),held=True)
    case("style precision hold",script(event(),styles=(style(outline="1.234567890123456"),)),held=True)
    case("style exponent skipped with known malformed field",script(event(),styles=(style(font="5.4e1",margin="bad"),d)),known=142)
    case("style limit hold",script(event(),styles=tuple([d]+[style("S"+str(i)) for i in range(512)])),held=True)
    case("logical row limit hold",script(event(r"\N"*50000)),held=True)
    case("raw dimension exponent hold",raw='{"op":"band","text":"","width":1e2,"height":600}',held=True)
    case("raw dimension outside u32",raw='{"op":"band","text":"","width":4294967296,"height":600}',held=True)
    case("whole numerical hold",raw='{"op":"band","text":"","width":3840,"height":600,"ignored":1e2}',held=True)
    case("input bytes hold",request("x"*(8*1024*1024))["text"],held=True)
    with tempfile.TemporaryDirectory(prefix="vr-overlay-band-oracle-") as t:
        root=Path(t)
        (root/"src").mkdir()
        (root/"Cargo.toml").write_text('[package]\nname="vr-overlay-band-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (root/"src/main.rs").write_text(extracted())
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(root/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=root,env=env,check=True,timeout=180)
        rust=root/"target/debug/vr-overlay-band-oracle"
        passed=held=0
        for label,raw,hold,known in cases:
            actual=json.loads(subprocess.run([str(DRIVER)],input=raw.encode(),capture_output=True,check=True,timeout=45).stdout)
            if hold:
                assert actual["status"]==503 and "body" not in actual,(label,actual["status"])
                held+=1
                continue
            expected=json.loads(subprocess.run([str(rust)],input=json.dumps([raw]).encode(),capture_output=True,check=True,timeout=45).stdout)[0]
            assert actual==expected,(label,repr(actual)[:500],repr(expected)[:500])
            if known is not missing:
                actual_height=None if actual["body"] is None else actual["body"]["height"]
                assert actual_height==known,(label,actual_height,known)
            passed+=1
        print("PASS",passed,"exact original Rust/C synthetic overlay bands;",held,"explicit unqualified holds",flush=True)

if __name__=="__main__":
    main()
