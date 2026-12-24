#!/usr/bin/env python3
"""Original Rust native subtitle receipt decisions, suffix and retry arithmetic.
All values are fictional markers. No actual upload/media/lease/FS/database.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CORE = ROOT / "backend/c/.deps/cmake-debug/vr_bili_subtitle_receipt_plan_fixture"
SRC = (ROOT / "rust/src/bili_subtitles.rs").read_text()


def cut(left, right):
    start = SRC.index(left)
    return SRC[start:SRC.index(right, start)]


def extracted():
    helpers = cut("fn completed_token(", "pub(crate) async fn retain_timeline(")
    backoff = cut("fn backoff_seconds(", "async fn mark_retry(")
    maximum = next(line for line in SRC.splitlines() if line.startswith("const MAX_ATTEMPTS:"))
    failure = next(line for line in SRC.splitlines() if "let failed = record.attempts >= MAX_ATTEMPTS;" in line)
    failure = failure.strip().replace("record.attempts", "attempts")
    block = cut("        // P2 is Chinese dubbed audio", "        // Refresh the lease")
    warning = next(line for line in block.splitlines() if "tracing::warn!" in line)
    block = block.replace(warning, "")
    for marker in ("skip_p2_english", "skip_completed", "skip_legacy_chinese"):
        block = block.replace("continue;", 'return Ok("' + marker + '");', 1)
    assert "continue;" not in block
    return '''
use serde_json::{Value,json};
enum AppError {Conflict(String)}
const CHINESE:&str="zh";
const ENGLISH:&str="en";
''' + maximum + "\n" + helpers + backoff + '''
struct Track<'a> {lan:&'a str,sha:String}
struct Record {submitted:Value}
fn diagnose(part:usize,cid:i64,track:Track<'_>,record:Record,sha:String)->Result<&'static str,AppError>{
''' + block + '''
    Ok("no_prior_receipt")
}
fn run(v:&Value)->Value {
    let op=v["op"].as_str().unwrap();
    if op=="receipt" {
        let submitted=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();
        let track=Track{lan:v["lang"].as_str().unwrap(),sha:v["track"].as_str().unwrap().to_owned()};
        return match diagnose(v["part"].as_u64().unwrap() as usize,v["cid"].as_i64().unwrap(),
            track,Record{submitted},v["legacy"].as_str().unwrap().to_owned()) {
            Ok(x)=>json!({"status":200,"result":x}),
            Err(AppError::Conflict(e))=>json!({"status":409,"detail":e})
        };
    }
    if op=="timeline" {
        return json!({"status":200,"result":timeline_key(v["source"].as_str().unwrap())});
    }
    let attempts=v["attempts"].as_i64().unwrap() as i32;
''' + failure + '''
    json!({"status":200,"result":{"seconds":backoff_seconds(attempts),"exhausted":failed}})
}
fn main(){
    use std::io::Read;
    let mut s=String::new();
    std::io::stdin().read_to_string(&mut s).unwrap();
    let v:Value=serde_json::from_str(&s).unwrap();
    println!("{}",json!(v.as_array().unwrap().iter().map(run).collect::<Vec<_>>()));
}
'''


def raw(v):
    return json.dumps(v, ensure_ascii=False, separators=(",", ":"))


def receipt(v, *, lang="zh", part=0, cid=17, track="fiction-track", legacy="fiction-legacy"):
    return dict(op="receipt", raw=raw(v), lang=lang, part=part, cid=cid, track=track, legacy=legacy)


def timeline(s):
    return dict(op="timeline", source=s)


def retry(a):
    return dict(op="retry", attempts=a)


def main():
    with tempfile.TemporaryDirectory(prefix="vr-bili-subtitle-receipt-plan-oracle-") as tmp:
        p = Path(tmp)
        (p / "src").mkdir()
        (p / "Cargo.toml").write_text(
            '[package]\nname="vr-bili-subtitle-receipt-plan-oracle"\nversion="0.0.0"\nedition="2021"\n[dependencies]\nserde_json="=1.0.154"\n')
        (p / "src/main.rs").write_text(extracted())
        env = dict(os.environ, CARGO_NET_OFFLINE="true", CARGO_BUILD_JOBS="1", CARGO_TARGET_DIR=str(p / "target"))
        subprocess.run(["cargo", "build", "--offline", "--jobs", "1", "--quiet"], cwd=p, env=env, check=True, timeout=180)
        rust = p / "target/debug/vr-bili-subtitle-receipt-plan-oracle"
        cases = []
        # Every precedence combination, with all Value types incl null and false.
        for lang in ("zh", "en"):
            for part in (0, 1, 2, 2**64-1):
                for mask in range(8):
                    for val in (None, False, 0, 1.25, "", [], {}, {"marker": [1, 2]}):
                        keys = [f"17:{lang}:fiction-track", "17:zh:fiction-legacy", f"17:{lang}:fiction-other"]
                        cases.append(receipt({k: val for i,k in enumerate(keys) if mask & (1 << i)},
                                             lang=lang, part=part))
        for v in (None, False, 0, 1.25, "17:zh:fiction-track", [], ["17:zh:fiction-track"], [{"17:zh:fiction-track":None}]):
            cases.append(receipt(v))
        cases.extend([
            receipt({"17:zh":None}),
            receipt({"17:zh:":None}),
            receipt({"17:zh":None, "17:zhish:fiction-track":None, "170:zh:fiction-track":None}),
            receipt({"017:zh:fiction-track":None, "17:en:fiction-track":None}),
            receipt({"prefix17:zh:fiction-track":None, "17:ZH:fiction-track":None}),
            receipt({"17:zh:fiction-track-other":None}),
            receipt({"17:zh:fiction-track\0":None}),
            receipt({"17:zh:fiction-other":None}, track=""),
            receipt({"17:zh:":None}, track="", legacy=""),
            receipt({"17:zh:fiction-track":None}, track="fiction-track", legacy="fiction-track"),
            receipt({"17:zh:中文\0标记":None}, track="中文\0标记"),
            receipt({"17:zh:中文\0标记":None}, track="中文"),
            receipt({"17:zh:中文":None}, track="中文\0标记"),
            receipt({"17:zh:fiction\0legacy":None}, legacy="fiction\0legacy"),
            receipt({"17:en:fiction\0legacy":None}, lang="en", legacy="fiction\0legacy"),
            receipt({"17:zh:fiction:marker":None}, track="fiction:marker"),
            receipt({"17:zh:fiction:marker":None}, track="fiction"),
            receipt({"-9223372036854775808:zh:fiction-track":None}, cid=-(2**63)),
            receipt({"9223372036854775807:zh:fiction-track":None}, cid=2**63-1),
            receipt({"0:en:fiction-track":None}, cid=0, lang="en"),
            receipt({"-17:zh:fiction-other":None}, cid=-17),
            receipt({"17:zh:fiction-track":1e100}),
            receipt({"17:zh:fiction-track":-1e-100}),
            dict(receipt({}), raw='{"17:zh:fiction-track":null,"17:zh:fiction-track":false}'),
            dict(receipt({}), raw='{"17:zh:fiction-track":false,"17:zh:fiction-track":null}'),
            dict(receipt({}), raw='{"17:zh:fiction-track":0,"nested":{"17:zh:fiction-track":null}}'),
            dict(receipt({}), raw='{"17:zh:fiction-tr\\u0061ck":null}'),
            dict(receipt({}), raw='{"17:zh:fiction\\u0000track":null}',track="fiction\0track"),
            receipt({"17:zh:"+"x"*65536:None},track="x"*65536),
        ])
        cases.extend(timeline(s) for s in (
            "", "subtitle.srt", "/subtitle.srt", "fiction/subtitle.srt", "fiction//subtitle.srt",
            "fiction/subtitle.srt/subtitle.srt", "fiction/subtitle.srt/", "fiction/subtitle.SRT",
            "fiction/subtitle.srt.more", "fiction/subtitle.srt\n", "fiction/segments.json",
            "标记/字幕/subtitle.srt", "fiction\0/subtitle.srt", "fiction/subtitle.srt\0",
            "x"*(65536-len("/subtitle.srt"))+"/subtitle.srt", "x"*65536))
        cases.extend(retry(a) for a in [-(2**31), -(2**31)+1, *range(-80, 101), 2**31-2, 2**31-1])
        data = raw(cases).encode()
        expected = json.loads(subprocess.check_output([str(rust)], input=data))
        actual = json.loads(subprocess.check_output([str(CORE)], input=data))
        assert len(actual) == len(expected) == len(cases)
        for i, (a,b) in enumerate(zip(actual,expected)):
            assert a == b, (i, cases[i]["op"], a, b)
        print("PASS", len(cases), "actual original Rust/C synthetic receipt, suffix and retry arithmetic cases")
        holds = [
            dict(receipt({}),raw="malformed"),
            dict(receipt({}),raw=""),
            dict(receipt({}),raw=" "*(2*1024*1024+1)),
            dict(receipt({}),raw="["*128+"0"+"]"*128),
            dict(receipt({}),raw='{"value":1e999}'),
            dict(receipt({}),raw='{"value":"\\ud800"}'),
            receipt({},lang="auto"),
            receipt({},track="x"*65537),
            receipt({},legacy="x"*65537),
            receipt({},part=-1),
            receipt({},cid=2**63),
            timeline("x"*65537),
            dict(timeline(""),source=None),
            retry(2**31),
            retry(-(2**31)-1),
        ]
        actual = json.loads(subprocess.check_output([str(CORE)], input=raw(holds).encode()))
        assert len(actual) == len(holds)
        for a in actual:
            assert a["status"] == 501 and "result" not in a, a
        print("PASS",len(holds),"C-only synthetic input qualification holds")


if __name__ == "__main__":
    main()
