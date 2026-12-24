#!/usr/bin/env python3
"""Offline login dedup against source-extracted Rust serve expressions."""
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile

from realtime_contract_differential import C, RUST, S, js, sub, client


START=S.index("for data in rows{",S.index("_=login_poll.tick()"))
STOP=S.index("if !connected{break;}",START)
LOOP=S[START:STOP]
COMPARE=LOOP[LOOP.index("let platform="):LOOP.index("if !send(")]
EVENT=LOOP[LOOP.index('json!({"v":1'):LOOP.index(")).await {")+1]
EVENT=EVENT.replace("Uuid::new_v4()","id").replace("Utc::now()","at")
INSERT=LOOP[LOOP.index("last_login.insert("):LOOP.index(";",LOOP.index("last_login.insert("))+1]
assert 'last_login.get(&platform)==Some(&data)' in COMPARE
assert 'last_login.insert(platform,data)' in INSERT
assert '"name":"login_session.updated"' in EVENT
ORACLE=RUST.replace("let mut topics=HashSet", "let mut last_login=std::collections::HashMap::<String,Value>::new();let mut topics=HashSet",1)
ORACLE=ORACLE.replace('let mut message=Value::Null;', 'let mut login_events=Vec::<Value>::new();let mut login_ok=true;let mut message=Value::Null;',1)
ORACLE=ORACLE.replace('"reset"=>{topics.clear();', '"reset"=>{last_login.clear();topics.clear();',1)
ORACLE=ORACLE.replace('topics=updated;', 'if clear_login{last_login.clear();}topics=updated;',1)
ORACLE=ORACLE.replace('      "origin"=>{', '''
      "login_poll"=>{
        if topics.contains("publishing"){
          let rows:Vec<Value>=serde_json::from_str(v["raw"].as_str().unwrap()).unwrap();
          let fail=v["fail_at"].as_u64().unwrap_or(u64::MAX);
          for data in rows{
          '''+COMPARE+'''
            if login_events.len() as u64==fail{login_ok=false;break;}
            login_events.push('''+EVENT+''');
          '''+INSERT+'''
          }
        }
      },
      "origin"=>{''',1)
ORACLE=ORACLE.replace('if let Some(a)=allowed{', 'if command=="login_poll"{output["login_events"]=json!(login_events);output["login_ok"]=json!(login_ok);}\n    if let Some(a)=allowed{',1)


def wire_equal(a,b):
    if type(a) is not type(b):return False
    if isinstance(a,dict):return a.keys()==b.keys() and all(wire_equal(a[k],b[k]) for k in a)
    if isinstance(a,list):return len(a)==len(b) and all(wire_equal(x,y) for x,y in zip(a,b))
    if isinstance(a,float) and a==b==0:return math.copysign(1,a)==math.copysign(1,b)
    return a==b


def poll(*rows,fail_at=None):
    result={"command":"login_poll","raw":js(rows)}
    if fail_at is not None:result["fail_at"]=fail_at
    return result


def row(platform,num,state="starting",message=None):
    return {"id":f"abcdef01-1111-4111-8111-{num:012d}","platform":platform,
            "account_name":"synthetic","state":state,"message":message,"browser_url":None,
            "created_at":"2026-01-01T00:00:00Z","finished_at":None}


def original_cases():
    a=row("douyin",1,message={"a":1,"b":[True,None,"中\0文"]})
    b=row("xiaohongshu",2)
    c=row("kuaishou",3)
    yield poll(a,b,c)  # unsubscribed: ignored
    yield sub("publishing")
    yield poll(b,a,c)
    yield poll(a,b,c)  # per-key cache independent of supplied order
    yield poll(dict(reversed(list(a.items()))),b,c)
    yield poll({**a,"message":{"b":[True,None,"中\0文"],"a":1}},b,c)
    yield poll(a,c)  # missing b does not evict
    yield poll()
    yield poll(b)  # b reappears unchanged
    yield poll({**a,"message":{"a":1.0,"b":[True,None,"中\0文"]}})  # integer versus real
    yield poll({**a,"message":{"a":1.0,"b":[None,True,"中\0文"]}})  # array order
    yield poll({**a,"message":-0.0})
    yield poll({**a,"message":0.0})  # signed real zeros compare equal
    yield poll({**a,"message":0})  # but real versus integer does not
    yield poll({**a,"message":-1})
    yield poll({**a,"message":18446744073709551615})
    yield poll({**a,"message":18446744073709551614})
    yield sub("publishing","queue")
    yield poll({**a,"message":18446744073709551614},b,c)
    yield client({"op":"pong"})
    yield client({"op":"set_subscriptions","topics":["bogus"]})
    yield {"command":"gap"}
    yield poll(b,c)
    a2={**a,"state":"ready","id":"abcdef01-1111-4111-8111-000000000004"}
    b2={**b,"message":"synthetic change"}
    c2={**c,"state":"finished"}
    yield poll(c2,b2,a2,fail_at=1)
    # Pure postfailure probe only: real Rust stops the connection on false;
    # verify prior acknowledged row cached, failed/later untouched.
    yield poll(c2,b2,a2)
    yield poll(a2,b2,c2)
    yield poll({**a2,"state":"done"},fail_at=0)
    yield poll(a2,b2,c2)
    yield poll({**a2,"state":"done"})
    yield sub("queue")
    yield poll(a,b,c)
    yield sub("publishing")
    yield poll(a,b,c)
    yield {"command":"reset"}
    yield sub("publishing")
    yield poll(a,b,c)


def run(binary,cases):
    inp=("\n".join(js(v) for v in cases)+"\n").encode()
    return [json.loads(x) for x in subprocess.check_output([str(binary)],input=inp).splitlines()]


def main():
    libs=Path(os.environ["VIDEOROLL_SERDE_JSON_RLIB"]).resolve().parent
    cases=list(original_cases())
    with tempfile.TemporaryDirectory(prefix="vr-realtime-login-cache-") as td:
        src=Path(td)/"main.rs";out=Path(td)/"oracle";src.write_text(ORACLE)
        keys=("SERDE_JSON","HTTP","UUID","REQWEST")
        subprocess.run(["rustc","--edition","2021",str(src),"-L",f"dependency={libs}",
                        *[f"--extern={k.lower()}={os.environ['VIDEOROLL_'+k+'_RLIB']}" for k in keys],"-o",str(out)],check=True)
        want=run(out,cases);got=run(C,cases)
        assert len(want)==len(got)==len(cases)
        for i,(a,b) in enumerate(zip(want,got)):
            assert wire_equal(a,b),(i,cases[i],a,b)
        # Defensive holds beyond the source-projected SQL/Value input.
        # Valid row first must not leak an event/cache on invalid latter row.
        a=row("douyin",1);b=row("kuaishou",2)
        malformed=[
            poll(a,a),poll(a,row("unsupported",2)),poll(a,"scalar"),
            {"command":"login_poll","raw":'['+js(a)+',{"platform":"kuaishou","message":{"nested":1,"nested":2}}]'},
            poll(a,{**b,"message":[0]*4097}),
            {"command":"login_poll","raw":"{}"},
            {"command":"login_poll","raw":"["},
        ]
        for bad in malformed:
            trial=run(C,[sub("publishing"),bad,poll(a)])
            assert trial[1]["login_ok"] is False and trial[1]["login_events"]==[],bad
            assert trial[2]["login_ok"] is True and len(trial[2]["login_events"])==1,bad
        # A new process/connection starts independently; no global cache.
        assert run(C,[sub("publishing"),poll(a)])[1]["login_events"]==run(C,[sub("publishing"),poll(a)])[1]["login_events"]
        print(f"PASS {len(cases)} exact source-extracted login state vectors, {len(malformed)} conservative no-effect input holds; independent/reset cache, failed send")


if __name__=="__main__":
    main()
