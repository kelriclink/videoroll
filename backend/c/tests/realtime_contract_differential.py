#!/usr/bin/env python3
"""Actual original realtime topic/origin/NOTIFY codec + deterministic state
transition projection. Offline only, no DB, network, real user events.
"""
import json,os,subprocess,sys,tempfile
from pathlib import Path
REPO=Path(__file__).resolve().parents[3]
C=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else REPO/"backend/c/.deps/cmake-debug/vr_realtime_contract_test"
S=(REPO/"rust/src/realtime.rs").read_text()
FUN=S[S.index("const MAX_CLIENT_MESSAGE_BYTES:"):S.index("async fn ws(")].replace("axum::http::uri::Authority","http::uri::Authority")
DECODE=S[S.index("#[derive(Debug, Clone)]\nenum Change"):S.index("static BUS:")]
# State transitions wrap the original serve expressions in a deterministic
# step: no timers/socket; snapshots/IDs/timestamps injected. Actual full
# serve loop will be separately exercised on private mocked listener.
RUST=r'''
#![allow(dead_code)]
use http::{HeaderMap,header};
use serde_json::{Value,json};
use uuid::Uuid;
use std::{collections::HashSet,io::{self,BufRead}};
''' +FUN+DECODE+r'''
fn main(){
 let mut topics=HashSet::<String>::new();let mut dirty=HashSet::<String>::new();
 let id="00000000-0000-4000-8000-000000000001";let at="2026-12-23T06:00:00Z";
 for line in io::stdin().lock().lines(){
    let v:Value=serde_json::from_str(&line.unwrap()).unwrap();
    let command=v["command"].as_str().unwrap();
    let mut message=Value::Null;let mut close=0;let mut clear_login=false;let mut allowed=None;
    match command {
      "client"=>{
        let raw=v["raw"].as_str().unwrap();
        if raw.len()>MAX_CLIENT_MESSAGE_BYTES{close=1009;}
        else {match serde_json::from_str::<Value>(raw){
          Err(_)=>message=json!({"type":"error","detail":"invalid JSON"}),
          Ok(value)=>match value.get("op").and_then(Value::as_str){
            Some("pong")=>{},
            Some("set_subscriptions")=>match parse_topics(&value["topics"]){
              Ok(updated)=>{
                clear_login=!updated.contains("publishing")||!topics.contains("publishing");
                let mut sorted=updated.iter().cloned().collect::<Vec<_>>();sorted.sort();
                let added=updated.difference(&topics).cloned().collect::<Vec<_>>();
                topics=updated;
                message=json!({"type":"subscribed","topics":sorted});
                dirty.extend(added);
              },
              Err(detail)=>message=json!({"type":"error","detail":detail}),
            },
            _=>message=json!({"type":"error","detail":"unsupported operation"}),
          }
        }}
      },
      "notify"=>match decode_change(v["raw"].as_str().unwrap()){
        Some(Change::Invalidate{topics:changed,deleted_task})=>{
          let matching=changed.into_iter().filter(|topic|topics.contains(topic)).collect::<Vec<_>>();
          if !matching.is_empty(){
            if let Some(task)=deleted_task{message=json!({"v":1,"type":"event","event_id":id,"entity_id":task,
              "occurred_at":at,"topics":matching,"name":"task.deleted","data":{"id":task}});}
            dirty.extend(matching);
          }
        },
        _=>dirty.extend(topics.iter().cloned()),
      },
      "gap"=>dirty.extend(topics.iter().cloned()),
      "flush"=>{
        let mut changed=dirty.drain().filter(|topic|topics.contains(topic)).collect::<Vec<_>>();changed.sort();
        if !changed.is_empty(){message=json!({"type":"resync_required","reason":"committed_changes","topics":changed});}
      },
      "reset"=>{topics.clear();dirty.clear();message=json!({"type":"ready","connection_id":id,"heartbeat_seconds":20});},
      "heartbeat"=>message=json!({"type":"heartbeat"}),
      "snapshot"=>{let data=&v["data"];message=match v["topic"].as_str().unwrap(){
        "resources"=>json!({"v":1,"type":"event","event_id":id,"topics":["resources"],"name":"system.resources.sample","data":data}),
        "queue"=>json!({"v":1,"type":"event","event_id":id,"topics":["queue"],"name":"queue.broker.snapshot","data":data}),
        "publishing"=>json!({"v":1,"type":"event","event_id":id,"entity_id":data["id"],"occurred_at":at,
          "topics":["publishing"],"name":"login_session.updated","data":data}),
        _=>panic!(),
      }},
      "origin"=>{
        let mut h=HeaderMap::new();
        for (key,name) in [(header::ORIGIN,"origin"),(header::HOST,"host")]{
          if let Some(value)=v[name].as_str().and_then(|s|s.parse().ok()){h.insert(key,value);}
        }
        allowed=Some(allowed_origin(&h));
      },
      _=>panic!(),
    }
    // Dirty set after removal can contain unsubscribed IDs until flush;
    // only current topics are observable, and re-addition dirties anyway.
    let mut subscribed=topics.iter().cloned().collect::<Vec<_>>();subscribed.sort();
    let mut observable=dirty.iter().filter(|t|topics.contains(*t)).cloned().collect::<Vec<_>>();observable.sort();
    let mut output=json!({"message":message,"close":close,"clear_login":clear_login,"topics":subscribed,"dirty":observable});
    if let Some(a)=allowed{output["allowed"]=json!(a);}
    println!("{}",output);
 }
}
'''
def js(v):return json.dumps(v,ensure_ascii=False,separators=(",",":"))
def client(v):return {"command":"client","raw":js(v)}
def raw(v):return {"command":"client","raw":v}
def notify(v):return {"command":"notify","raw":js(v)}
def sub(*topics):return client({"op":"set_subscriptions","topics":topics})
def origins():
    for o,h in [("https://site.example","site.example"),("https://site.example:443","site.example:443"),
                ("http://SITE.example:8080/","site.example:8080"),("http://site.example","site.example:80"),
                ("https://site.example","site.example:80"),("https://other.example","site.example"),
                ("http://site.example:80","site.example"),("http://[::1]:8000","[::1]:8000"),
                ("http://site.example/path","site.example"),("http://site.example/?","site.example"),
                ("http://site.example/#","site.example"),("http://user@site.example","site.example"),
                ("http://user:pass@site.example","site.example"),("ftp://site.example","site.example"),
                ("null","site.example"),(None,"site.example"),("http://site.example",None),
                ("http://site.example","site.example:bad"),("http://site.example","site.example/"),
                ("http://site.example\0","site.example"),("http://site.example","site.example\r\n"),
                ("http://site.example/.","site.example"),("http://site.example/../","site.example"),
                (" http://site.example/","site.example"),("http://site%2eexample","site.example"),
                ("http://site.example","user@site.example"),("http://site.example","site.example:"),
                ("http://127.0.0.1","127.1"),("http://127.1","127.0.0.1"),("http://127.1","127.1"),
                ("http://[::1]","[0:0:0:0:0:0:0:1]"),("http://[0:0:0:0:0:0:0:1]","[::1]"),
                ("http://[0:0:0:0:0:0:0:1]","[0:0:0:0:0:0:0:1]") ]:
        yield {"command":"origin","origin":o,"host":h}
def sequence():
    u="67e55044-10b1-426f-9247-bb680e5fe0c8"
    topics=["task:"+u,"task:"+u.upper(),"task:"+u.replace("-",""),"task:{"+u+"}","task:URN:UUID:"+u]
    yield {"command":"reset"}
    yield sub("publishing","tasks"," tasks ","resources","queue","agents",*topics)
    yield {"command":"flush"}
    yield sub("tasks","resources",topics[0],topics[1])
    yield sub("publishing","queue",topics[2])
    yield sub("tasks","queue",topics[0])
    yield {"command":"flush"}
    yield {"command":"flush"}
    for v in (None,[],1,{"op":"pong"},{"op":"other"},{"op":"set_subscriptions"},{"op":"set_subscriptions","topics":{}},
              {"op":"set_subscriptions","topics":["tasks",1]},{"op":"set_subscriptions","topics":["all"]},
              {"op":"set_subscriptions","topics":["TASKS"]},{"op":"set_subscriptions","topics":["task:bad"]},
              {"op":"set_subscriptions","topics":["tasks"]*33},{"op":"set_subscriptions","topics":["\u3000tasks\u00a0","tasks",{ }]}):
        yield client(v)
    yield raw("{")
    yield raw('{"op":"pong","op":"set_subscriptions","topics":["queue"],"topics":["tasks"]}')
    yield raw('{"op":"pong","x":'+"["*125+"0"+"]"*125+"}")
    yield raw('{"op":"pong","x":'+"["*127+"0"+"]"*127+"}")
    yield raw('{"op":"pong"}'+" "*(8192-len('{"op":"pong"}')))
    yield raw('{"op":"pong"}'+" "*(8193-len('{"op":"pong"}')))
    yield sub("tasks",topics[0],topics[1],topics[2],"publishing")
    yield {"command":"flush"}
    yield notify({"topics":["queue","tasks",topics[0]],"kind":"task.deleted","entity_id":u.upper()})
    yield {"command":"flush"}
    yield notify({"topics":[topics[1]],"kind":"task.deleted","entity_id":"{"+u+"}"})
    yield notify({"topics":["resources"],"kind":"task.deleted","entity_id":u})
    yield notify({"topics":["publishing"],"kind":"changed"})
    yield {"command":"flush"}
    for v in ({"topics":[]},{"topics":["all"]},{"topics":["tasks"],"kind":"task.deleted","entity_id":"bad"},{"topics":["tasks"]*33}):
        yield notify(v);yield {"command":"flush"}
    yield {"command":"notify","raw":"{"};yield {"command":"flush"}
    yield {"command":"notify","raw":" "*8193};yield {"command":"flush"}
    yield {"command":"gap"};yield {"command":"flush"}
    yield {"command":"heartbeat"}
    yield {"command":"snapshot","topic":"resources","data":{"cpu":{"cores":2},"nvidia_gpu":None,"synthetic":True}}
    yield {"command":"snapshot","topic":"queue","data":{"queues":[{"name":"synthetic","ready":2}]}}
    yield {"command":"snapshot","topic":"publishing","data":{"id":u,"platform":"douyin","status":"synthetic"}}
    yield {"command":"snapshot","topic":"publishing","data":{"id":None,"synthetic":True}}
    yield {"command":"reset"};yield sub("queue");yield {"command":"flush"}
    # Large replacement churn remains bounded, removed dirty values are
    # observationally equivalent because re-added topics must resync.
    for i in range(80):
        yield sub(*[f"task:{i*32+j:032x}" for j in range(32)])
    yield {"command":"flush"}
    yield from origins()
def normalize(v):
    m=v["message"]
    if isinstance(m,dict) and m.get("name")=="task.deleted":m["topics"].sort()
    return v
def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    with tempfile.TemporaryDirectory(prefix="vr-realtime-contract-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(RUST)
        keys=("SERDE_JSON","HTTP","UUID","REQWEST")
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
                        *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in keys],"-o",str(out)],check=True)
        cases=list(sequence())
        inp=("\n".join(js(v) for v in cases)+"\n").encode()
        want=[normalize(json.loads(x)) for x in subprocess.check_output([str(out)],input=inp).splitlines()]
        got=[normalize(json.loads(x)) for x in subprocess.check_output([str(C)],input=inp).splitlines()]
        assert len(want)==len(got)==len(cases)
        stricter={
            ("http://site.example","site.example:bad"),("http://site.example/.","site.example"),
            ("http://site.example/../","site.example"),(" http://site.example/","site.example"),
            ("http://site%2eexample","site.example"),("http://site.example","user@site.example"),
            ("http://site.example","site.example:"),("http://127.1","127.0.0.1"),
            ("http://[0:0:0:0:0:0:0:1]","[::1]"),
        }
        seen=set()
        for i,(a,b) in enumerate(zip(want,got)):
            case=cases[i];key=(case.get("origin"),case.get("host"))
            if case["command"]=="origin" and key in stricter:
                assert a.get("allowed") is True and b.get("allowed") is False,(key,a,b)
                assert {**a,"allowed":False}==b
                seen.add(key)
            else:assert a==b,(i,js(case)[:180],a,b)
        assert seen==stricter
        print(f"PASS {len(cases)-len(seen)} exact original source codec/state/origin observable vectors + {len(seen)} conservative origin refusals; 80x32 topic churn, task.deleted topic set normalized only")
if __name__=="__main__":main()
