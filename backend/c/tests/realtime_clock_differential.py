#!/usr/bin/env python3
"""Pure synthetic deadline reducer vs pinned Tokio source expressions."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_realtime_clock_contract_test"
S=(REPO/"rust/src/realtime.rs").read_text()
LOCK=(REPO/"rust/Cargo.lock").read_text()
TOKIO=Path(os.environ["VIDEOROLL_TOKIO_INTERVAL_SOURCE"]).resolve()
assert TOKIO.parts[-4:]==("tokio-1.54.1","src","time","interval.rs")
assert 'name = "tokio"\nversion = "1.54.1"' in LOCK
T=TOKIO.read_text()
NAMES=("flush","queue_poll","heartbeat","resource_poll","login_poll")
PERIODS=[re.search(r"let mut "+name+r" = interval\((Duration::from_\w+\(\d+\))\);",S)[1] for name in NAMES]
assert "flush.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);" in S
assert "queue_poll.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);" in S
assert not any(name+".set_missed_tick_behavior" in S for name in NAMES[2:])
assert "heartbeat.tick().await;\n    resource_poll.tick().await;\n    let mut login_poll" in S
GUARDS=[]
for name in NAMES:
    match=re.search(r"_="+name+r"\.tick\(\)\s*(?:,\s*if\s+([^=\n]+))?=>",S)
    assert match,name
    GUARDS.append(match[1].strip() if match[1] else "true")
METHOD=T[T.index("impl MissedTickBehavior {"):T.index("impl Default for MissedTickBehavior")]
DEFAULT=T[T.index("impl Default for MissedTickBehavior"):T.index("pub struct Interval")]
assert re.search(r"fn default\(\) -> Self \{\s*Self::Burst\s*\}",DEFAULT)
NEXT=T[T.index("let next = if now > timeout + Duration::from_millis(5)"):].split(";",1)[0]+";"
NEXT=NEXT.replace("self.missed_tick_behavior","behavior").replace("self.period","period")
ORACLE=r'''
#![allow(dead_code)]
use serde_json::{Value,json};
use std::{time::Duration,collections::HashSet,io::{self,BufRead}};
type Instant=Duration; // relative injected ns, no runtime clock or real timer
enum MissedTickBehavior{Burst,Delay,Skip}
'''+METHOD+r'''
fn main(){
 let periods=['''+",".join(PERIODS)+r'''];
 let mut next=[Duration::ZERO;5];let mut initialized=false;
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let mut scheduled=Value::Null;
    let status=if v["command"]=="init"{
       for (i,a) in v["anchors"].as_array().unwrap().iter().enumerate(){
           next[i]=Duration::from_nanos(a.as_u64().unwrap());
       }
       next[2]+=periods[2];next[3]+=periods[3];initialized=true;"initialized"
    }else{
       let kind=v["branch"].as_u64().unwrap() as usize;
       let topics:HashSet<String>=v["topics"].as_array().unwrap().iter().map(|x|x.as_str().unwrap().into()).collect();
       let dirty=if v["raw_dirty"].as_bool().unwrap(){vec![()]}else{vec![]};
       let enabled=['''+",".join(GUARDS)+r'''];
       let now=Duration::from_nanos(v["now"].as_u64().unwrap());
       if !initialized||kind>=5{"held"}
       else if !enabled[kind]||now<next[kind]{"wait"}
       else{
          let timeout=next[kind];let period=periods[kind];
          let behavior=if kind<2{MissedTickBehavior::Skip}else{MissedTickBehavior::Burst};
          let new_deadline={
            '''+NEXT+r'''
            next
          };
          next[kind]=new_deadline;scheduled=json!(timeout.as_nanos() as u64);"fired"
       }
    };
    println!("{}",json!({"status":status,"initialized":initialized,
       "next":next.map(|x|x.as_nanos() as u64),"scheduled":scheduled}));
 }
}
'''


def init(*anchors):
    return {"command":"init","anchors":anchors}


def tick(branch,now,*topics,dirty=False):
    return {"command":"tick","branch":branch,"now":now,"topics":topics,"raw_dirty":dirty}


NS=1_000_000_000
MS=1_000_000


def sequence():
    yield tick(0,0,dirty=True)
    yield init(100,200,300,400,500)
    yield tick(0,99,dirty=True)
    yield tick(0,100)  # disabled despite immediate deadline
    yield tick(0,100,dirty=True)
    yield tick(0,800*MS+100+5*MS,dirty=True)
    yield tick(0,1600*MS+100+5*MS+1,dirty=True)
    yield tick(0,6*NS+555*MS,dirty=True)
    # Empty filtered flush: removed raw dirty topic still consumes tick,
    # even when current subscription set is empty.
    yield tick(0,10*NS,dirty=True)
    yield tick(0,10*NS+1,"tasks",dirty=True)
    # Inactive queue retains its immediate deadline until subscribed.
    yield tick(1,55*NS)
    yield tick(1,55*NS,"queue")
    yield tick(1,60*NS+199,"queue")
    yield tick(1,60*NS+200,"queue")
    yield tick(1,90*NS)  # disabled after prior subscription
    yield tick(1,90*NS,"queue")
    # Burst traverses each missed deadline, independent of selected branch.
    yield tick(2,80*NS)
    yield tick(3,80*NS)  # disabled
    yield tick(4,80*NS)  # disabled
    yield tick(2,80*NS)
    yield tick(2,80*NS)
    yield tick(2,80*NS)
    yield tick(2,80*NS+300)
    yield tick(2,80*NS+300)
    for _ in range(5):yield tick(3,80*NS,"resources")
    for _ in range(5):yield tick(4,80*NS,"publishing")
    yield tick(4,80*NS)
    yield tick(4,80*NS,"publishing")
    # Start new connection: all five distinct anchors reset independently.
    yield init(20*NS,20*NS+500,20*NS+1000,20*NS+2000,20*NS+3000)
    yield tick(4,20*NS+2999,"publishing")
    yield tick(4,20*NS+3000,"publishing")
    yield tick(3,23*NS+1999,"resources")
    yield tick(3,23*NS+2000,"resources")
    yield tick(2,40*NS+999)
    yield tick(2,40*NS+1000)
    yield tick(1,20*NS+500,"queue")
    yield tick(0,20*NS,dirty=True)
    yield tick(5,80*NS,dirty=True)


def run(binary,cases):
    data=("".join(json.dumps(v)+"\n" for v in cases)).encode()
    return [json.loads(line) for line in subprocess.check_output([str(binary)],input=data).splitlines()]


def main():
    lib=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve()
    cases=list(sequence())
    with tempfile.TemporaryDirectory(prefix="vr-realtime-clock-oracle-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(ORACLE)
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={lib.parent}",
                        f"--extern=serde_json={lib}","-o",str(out)],check=True)
        want,got=run(out,cases),run(C,cases)
        assert len(want)==len(got)==len(cases)
        for i,(a,b) in enumerate(zip(want,got)):assert a==b,(i,cases[i],a,b)
    # uint64 ns arithmetic holds without advancing a prior deadline.
    top=2**64-1
    boundary=[init(0,0,0,0,0),init(0,0,top,0,0),
              init(top-1,top-1,0,0,top-1),
              tick(0,top,dirty=True),tick(1,top,"queue"),tick(4,top,"publishing")]
    got=run(C,boundary)
    assert got[1]=={**got[0],"status":"held"} and got[2]["status"]=="initialized"
    for result in got[3:]:assert result=={**got[2],"status":"held"},result
    # Skip path with long lateness (rather than timeout+p overflow).
    late=run(C,[init(0,0,0,0,0),tick(0,top,dirty=True)])
    assert late[1]=={**late[0],"status":"held"}
    print(f"PASS {len(cases)} exact source-extracted Tokio/realtime clock vectors + 5 checked overflow holds; no timer or select ordering")


if __name__=="__main__":
    main()
