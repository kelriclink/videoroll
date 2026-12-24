#!/usr/bin/env python3
"""Differential test of dormant typed original RAG hit projection; no retrieval."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile
from uuid import UUID

ROOT = Path(__file__).resolve().parents[3]
C = ROOT / "backend/c/.deps/cmake-debug/vr_rag_original_hit_driver"
ORIGINAL = (ROOT / "rust/src/rag_original_v1.rs").read_text()
RAG = (ROOT / "rust/src/rag.rs").read_text()
NORMALIZE = ORIGINAL[ORIGINAL.index("fn normalize("):ORIGINAL.index("fn stopword(")]
ROW = ORIGINAL[ORIGINAL.index("struct Row {"):ORIGINAL.index("pub(crate) async fn reviewed_identities(")]
HIT = RAG[RAG.index("#[derive(Debug, Serialize, Deserialize, Clone)]\npub struct SearchHit"):
          RAG.index("#[derive(Debug, Serialize, Deserialize, Clone)]\n#[serde(default)]\npub struct RagConfig")]
START = ORIGINAL.index(".map(|row| (normalize(&row.term), row.hit()))")
MAP = ORIGINAL[START:START + len(".map(|row| (normalize(&row.term), row.hit()))")]
RUST = r'''
use std::io::{self,BufRead};
use serde::{Serialize,Deserialize};
use serde_json::{Value,json};
use uuid::Uuid;
''' + HIT + NORMALIZE + ROW + r'''
fn row(v:&Value)->Row {
    let s=|key| v[key].as_str().unwrap().to_owned();
    Row {
        id:Uuid::parse_str(&s("id")).unwrap(),
        item_type:s("item_type"),term:s("term"),translation:s("translation"),
        title:s("title"),content:s("content"),description:s("description"),domain:s("domain"),
        score:f64::from_bits(u64::from_str_radix(&s("score_bits"),16).unwrap())
    }
}
fn entry(hit:SearchHit)->Value {
    let bits=format!("{:016x}",hit.score.to_bits());
    json!({"hit":hit,"score_bits":bits})
}
fn main(){
    for line in io::stdin().lock().lines(){
        let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
        if let Some(s)=v.get("normalize"){
            println!("{}",json!({"ok":true,"key":normalize(s.as_str().unwrap())}));
        } else {
            let rows:Vec<Row>=v["rows"].as_array().unwrap().iter().map(row).collect();
            let entries:Vec<Value>=if v["reviewed"].as_bool().unwrap(){
                let reviewed:Vec<_>=rows.into_iter()''' + MAP + r'''.collect();
                reviewed.into_iter().map(|(key,hit)|{
                    let mut value=entry(hit);
                    value["key"]=json!(key);
                    value
                }).collect()
            } else {
                rows.into_iter().map(Row::hit).map(entry).collect()
            };
            println!("{}",json!({"ok":true,"hits":entries}));
        }
    }
}
'''

SPACE = "\t\n\v\f\r \u0085\u00a0\u1680" + "".join(map(chr, range(0x2000, 0x200b))) + "\u2028\u2029\u202f\u205f\u3000"
ALL_QUALIFIED = set(range(0x100)) | {0x130, 0x131} | set(range(0x300, 0x400)) | \
    set(range(0x3400, 0xa000)) | set(range(0xff21, 0xff5b)) | \
    {0x200b, 0x2010, 0x2013, 0x2014, 0x2019, 0x1f600} | set(map(ord, SPACE))


def bits(x):
    return struct.pack(">d", x).hex()


def row(i=1, **changes):
    r = dict(id=str(UUID(int=i)), item_type="term", term="  PCB-Width_TEST ",
             translation="合成译文\n", title="合成标题", content="合成正文",
             description="  示例说明  ", domain="synthetic", score_bits=bits(1.0))
    r.update(changes)
    return r


def case(rows=(), reviewed=False):
    return dict(rows=list(rows), reviewed=reviewed)


def cases():
    yield case()
    yield case(reviewed=True)
    yield case([row()])
    yield case([row()], reviewed=True)
    yield case([row(item_type="document"), row(item_type="Term"), row(item_type="term\0"), row(item_type="")])
    yield case([row(term="", translation="", title="", content="", description="", domain="")], reviewed=True)
    yield case([row(item_type="document", term="", title="", content="", description="", domain="")])
    yield case([row(term="\0İ Σ_σ", translation="A\0B\n", domain="\n域", description="😀\r\nX",
                    title="ignored", content="ignored", score_bits=bits(-0.0))], reviewed=True)
    yield case([row(item_type="else", term="unused\U0001fae0", title=" \U0001fae0\n\0", content="\U00020000")])
    yield case([row(term="ＡＢＣ / X-Y_z · a–b—c‐d" + SPACE, domain="\0", description="x\n")], reviewed=True)
    yield case([row(2, term="PCB"), row(1, term="pcb"), row(2, term="PCB ", translation="different")], reviewed=True)
    yield case([row(term="not stored normal", normalized_term="ignored persisted identity")], reviewed=True)
    yield case([row(term="-" * 8000 + "  A", title="discarded"), row(item_type="document", content="中" * 6000)])
    yield case([row(i + 100, score_bits=f"{n:016x}") for i, n in enumerate((
        0, 0x8000000000000000, 1, 0x8000000000000001,
        0x0010000000000000, 0x3ff0000000000000, 0xbff0000000000000,
        0x3fe0000000000000, 0x3ff0000000000001, 0x7fefffffffffffff,
        0xffefffffffffffff, 0x4000000000000000))])
    yield case([row(i, term=str(i)) for i in range(64)], reviewed=True)
    # Exact input ceiling; no truncation in the original projection.
    r = row(term="", translation="", title="", content="", description="", domain="")
    r["term"] = "X" * (1024 * 1024 - len("term"))
    yield case([r])
    yield dict(normalize="")
    yield dict(normalize=SPACE)
    yield dict(normalize=" -_ \n")
    yield dict(normalize="\x1c\x1d\x1e\x1f")
    yield dict(normalize="\u200b \u2019 \0")
    yield dict(normalize="ΟΣ ΟΣΑ ΟΣ\u0301 Ο\u0345Σ ΟΣ\u0345Α Α‐Σ Α-Σ Α_Σ")
    yield dict(normalize="İIıi ß ẞ".replace("ẞ", "SS"))
    for cp in SPACE:
        yield dict(normalize=cp + "A" + cp + "_-" + cp + "B" + cp)
    rng = random.Random(5201)
    chars = ["A", "b", "é", "İ", "Σ", "σ", "\u0345", "\u0301", "中", "😀", "\n",
             "\0", "-", "_", " ", "‐", "–", "’", "Ａ", "ｚ", "ß", "/", "\u200b"]
    def random_text():
        return "".join(rng.choice(chars) for _ in range(rng.randrange(0, 24)))
    for i in range(180):
        rows = []
        for j in range(rng.randrange(0, 6)):
            rows.append(row(i * 10 + j, item_type=rng.choice(("term", "document", "", "TERM")),
                        term=random_text(), translation=random_text(), title=random_text(),
                        content=random_text(), description=random_text(), domain=random_text(),
                        score_bits=bits(rng.choice((-0.0, 0.0, 0.5, 1.0, -1.0, 2.0)))))
        yield case(rows, reviewed=bool(i % 2))


def scalar_cases():
    # Every qualified input scalar independently and in contexts probing
    # both sides of Greek sigma's conditional casing. Literal | separates
    # contexts without disappearing in normalize. Include all whitespace
    # before/transverse separators; these are tested independently above.
    for cp in sorted(ALL_QUALIFIED):
        c = chr(cp)
        yield dict(normalize=f"{c}|{c}Σ|A{c}Σ|AΣ{c}A|AΣ{c}")


def held_cases():
    yield case([row(term="x" * (1024 * 1024 + 1))])
    yield case([row(id="bad")])
    yield case([row(score_bits="7ff0000000000000")])
    yield case([row(score_bits="7ff8000000000000")])
    yield case([row(score_bits="bad")])
    yield case([row(translation=None)])
    yield case([row(item_type=3)])
    yield case([row(term="foo\u1e9e")], reviewed=True)
    yield case([row(term="\U0001fae0")], reviewed=True)
    yield case([row(), row(term="\U00020000")], reviewed=True)  # no partial list
    yield case([row(i) for i in range(65)])
    yield dict(normalize="x" * (1024 * 1024 + 1))
    yield dict(normalize=None)


def run(binary, values):
    data = ("".join(json.dumps(v, ensure_ascii=False) + "\n" for v in values)).encode()
    lines = subprocess.check_output([str(binary)], input=data, timeout=120).splitlines()
    return [json.loads(line) for line in lines]


def compare(rust, values):
    expected, actual = run(rust, values), run(C, values)
    assert len(expected) == len(actual) == len(values)
    for i, (a, b) in enumerate(zip(expected, actual)):
        assert a == b, (i, repr(values[i])[:200], repr(a)[:300], repr(b)[:300])
    return actual


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture-netns", action="store_true", required=True)
    parser.parse_args()
    libs = {key: Path(os.environ["VIDEOROLL_" + key.upper() + "_RLIB"]).resolve()
            for key in ("serde_json", "serde", "uuid")}
    with tempfile.TemporaryDirectory(prefix="vr-rag-original-hit-oracle-") as tmp:
        src = Path(tmp) / "main.rs"
        rust = Path(tmp) / "oracle"
        src.write_text(RUST)
        subprocess.run(["rustc", "--edition", "2021", str(src), "-L",
                        f"dependency={libs['serde_json'].parent}",
                        *[f"--extern={k}={v}" for k, v in libs.items()],
                        "-o", str(rust)], check=True, timeout=90)
        values = list(cases())
        actual = compare(rust, values)
        decisive = actual[3]["hits"][0]
        assert decisive["key"] == "pcb width test"
        assert decisive["hit"]["title"] == "  PCB-Width_TEST "
        assert decisive["hit"]["content"] == "术语：  PCB-Width_TEST \n译法：合成译文\n\n领域：synthetic\n说明：  示例说明  "
        assert [x["hit"]["id"] for x in actual[10]["hits"]] == [str(UUID(int=i)) for i in (2, 1, 2)]
        assert [x["key"] for x in actual[10]["hits"]] == ["pcb", "pcb", "pcb"]
        probes = list(scalar_cases())
        for at in range(0, len(probes), 2048):
            compare(rust, probes[at:at + 2048])
    held = list(held_cases())
    assert run(C, held) == [{"ok": False}] * len(held)
    assert json.loads(subprocess.check_output([str(C)], input=b'{"normalize":"\xff"}\n')) == {"ok": False}
    print(f"PASS {len(values)} exact source-extracted Rust/C synthetic row/key cases + "
          f"{len(probes)} qualified scalar contextual probes + {len(held)+1} holds; no corpus/query/DB/model")


if __name__ == "__main__":
    main()
