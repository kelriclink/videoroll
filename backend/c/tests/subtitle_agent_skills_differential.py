#!/usr/bin/env python3
"""Actual Rust/C Agent Skill metadata only, synthetic configured registry roots."""
import json
import os
import pathlib
import shutil
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
import source_recovery_differential as fixture
import subtitle_dictionary_differential as read
import subtitle_queue_async as async_test
P="/subtitle/agent/skills"
INSTRUCTIONS="synthetic instruction must never execute or appear"
OUTSIDE="synthetic outside root canary only"
original_env=fixture.env_for
extra={}
def env_for(root,db):
    return dict(original_env(root,db),**extra)
fixture.env_for=env_for
def seed(cfg):
    data=json.dumps(cfg,ensure_ascii=False).replace("'","''")
    fixture.sql(f"""INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.translate','{data}',7)
        ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,version=7""")
def snapshot():
    return fixture.sql("SELECT to_jsonb(a)::text FROM app_settings a WHERE key='subtitle.translate'")
def make(root,name,data=None,markdown=None):
    path=root/name;path.mkdir()
    if data is not None:
        (path/"skill.json").write_text(data if isinstance(data,str) else json.dumps(data,ensure_ascii=False))
    if markdown is not None:(path/"SKILL.md").write_text(markdown)
    return path
def main():
    global extra
    instances=[]
    try:
        db=fixture.initialize()
        async_test.write.gate="false"
        with tempfile.TemporaryDirectory(prefix="vr-agent-skills-diff-") as tmp:
            root=pathlib.Path(tmp)
            builtin=root/" builtin ";builtin.mkdir()
            user=root/"user";user.mkdir()
            outside=root/"outside";outside.mkdir()
            (outside/"canary.json").write_text(json.dumps({"name":"unsafe-outside","description":OUTSIDE}))
            (outside/"resource.md").write_text(OUTSIDE)
            alpha=make(builtin,"01-alpha",{"name":"　Alpha ","description":" Description　",
                  "domain":"　电路　技术, Code\n code ", "triggers":["t"+str(i) for i in range(25)],
                  "allowed_tools":[" Foo　 BAR ","foo BAR","İ","i̇",None,5],
                  "runnable":False,"run_mode":" custom ",
                  "instructions":INSTRUCTIONS})
            (alpha/"one.md").write_text(INSTRUCTIONS)
            (alpha/"link-in").symlink_to(alpha/"one.md")
            (alpha/"link-out").symlink_to(outside/"resource.md")
            (alpha/"folder").mkdir()
            obj=json.loads((alpha/"skill.json").read_text())
            obj["resources"]=["one.md",{"path":"link-in"},str(alpha/"one.md"),"folder","link-out",str(outside/"resource.md"),
                              {"path":"one.md"},"","absent",{"path":"\u0000one.md"}]
            (alpha/"skill.json").write_text(json.dumps(obj,ensure_ascii=False))
            make(builtin,"02-md",markdown="---\nname: Wrong-frontmatter\n---\nname: Actual MD\ndescription: body metadata\n"
                "domain:\n- Science\n- science\ntriggers: PCB, PCB, Chip\nallowed_tools:\n- web search\nrun_mode: guidance\n")
            make(builtin,"03-plain-md",markdown="name: ignored body\n"+INSTRUCTIONS)
            make(builtin,"04-invalid-json","{broken",markdown="---\n---\nname: should-not-fallback")
            make(builtin,"05-duplicate",r'{"name":"old","name":"Zeta","description":"wrong","description":"new"}')
            make(builtin,"06-wrong-type",{"name":23,"description":None,"runnable":"false","run_mode":"　",
                                         "domain":[None,2,"x"],"allowed_tools":" A, a "})
            make(builtin,".hidden",{"name":"Hidden"})
            make(builtin,"07-empty-name",{"name":"　"})
            make(builtin,"08-big",{"name":"oversized","ignored":"x"*(512*1024)})
            (builtin/"09-inside-meta.json").write_text(json.dumps({"name":"Metadata Link","description":"inside root"}))
            link=make(builtin,"10-meta-link")
            (link/"skill.json").symlink_to(builtin/"09-inside-meta.json")
            (builtin/"11-outside-dir").symlink_to(outside,target_is_directory=True)
            # An in-root child symlink is allowed and resolves canonical path.
            real=make(builtin,"12-real",{"name":"Alias Skill"})
            (builtin/"00-alias").symlink_to(real,target_is_directory=True)
            fifo=make(builtin,"13-fifo",markdown="plain markdown")
            os.mkfifo(fifo/"skill.json")
            malformed=make(builtin,"14-invalid-utf8")
            (malformed/"SKILL.md").write_bytes(b"\xff")
            invalid=os.fsencode(builtin)+b"/15-raw-\xff"
            os.mkdir(invalid)
            with open(invalid+b"/SKILL.md","wb") as f:f.write(b"plain")
            make(user,"01-duplicate",{"name":"alpha","description":"user duplicate"})
            make(user,"02-user",{"name":"User Only","domain":[" a ", "A", "two"]})
            extra={"VIDEOROLL_AGENT_BUILTIN_SKILLS_DIR":str(builtin),"VIDEOROLL_AGENT_SKILLS_DIR":str(user)}
            for binary in (fixture.RUST,fixture.C):
                instances.append(fixture.start(binary,root,db))
                instances.append(read.service(binary,root,db))
            def paired(cfg,label):
                seed(cfg);before=snapshot()
                for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                    a=read.call(instances[ri][2],prefix+P,headers)
                    b=read.call(instances[ci][2],prefix+P,headers)
                    assert a==b and a[0]==200,(label,a,b)
                    assert INSTRUCTIONS not in repr(a) and OUTSIDE not in repr(a)
                    if label=="default":
                        by={x["name"]:x for x in a[1]}
                        assert by["Alpha"]["resource_count"]==4 and by["Alpha"]["source"]=="builtin"
                        assert by["Alpha"]["domain"]==["电路 技术","Code"] and len(by["Alpha"]["triggers"])==20
                        assert by["Actual MD"]["domain"]==["Science"]
                        assert by["Zeta"]["description"]=="new"
                        assert by["Alias Skill"]["path"]==str(real)
                        assert by["06-wrong-type"]["runnable"] is True and by["06-wrong-type"]["run_mode"]=="agent_guidance"
                        assert "15-raw-�" in by and "Hidden" in by and "alpha" not in by
                    if label=="none":assert a[1]==[]
                assert before==snapshot()
                print("PASS",label,flush=True)
            paired({"rag_agent_skills_enabled":False},"default")
            paired({"rag_agent_builtin_skills_enabled":False},"user only")
            paired({"rag_agent_user_skills_enabled":False},"builtin only")
            paired({"rag_agent_builtin_skills_enabled":False,"rag_agent_user_skills_enabled":False},"none")
            paired({"rag_agent_builtin_skills_enabled":"false","rag_agent_user_skills_enabled":0},"malformed toggles")
            # Original path check omits metadata-file confinement; synthetic
            # canary only. C deliberately refuses outside-file links.
            unsafe=make(builtin,"16-unsafe")
            (unsafe/"skill.json").symlink_to(outside/"canary.json")
            seed({})
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                a=read.call(instances[ri][2],prefix+P,headers)
                b=read.call(instances[ci][2],prefix+P,headers)
                assert a[0]==b[0]==200
                assert any(x["name"]=="unsafe-outside" and x["description"]==OUTSIDE for x in a[1])
                assert OUTSIDE not in repr(b)
                assert [x for x in a[1] if x["name"]!="unsafe-outside"]==b[1]
            print("PASS outside metadata symlink safer refusal; only synthetic canary",flush=True)
            (unsafe/"skill.json").unlink()
            make(builtin,"17-bound",{"name":"bounded","domain":["x"+str(i) for i in range(4097)]})
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                assert read.call(instances[ri][2],prefix+P,headers)[0]==200
                assert read.call(instances[ci][2],prefix+P,headers)[0]==503
            (builtin/"17-bound"/"skill.json").unlink()
            print("PASS explicit list size safety bound",flush=True)
            before=snapshot()
            for i,prefix,headers in ((2,"/api/v1",read.API),(3,"",read.HEADER)):
                port=instances[i][2]
                with ThreadPoolExecutor(max_workers=2) as pool:
                    with async_test.locked("app_settings"):
                        first=pool.submit(read.call,port,prefix+P,headers)
                        async_test.wait_for(lambda:async_test.waiting("SELECT COALESCE((SELECT value_json FROM app_settings"))
                        second=pool.submit(read.call,port,prefix+P,headers)
                        time.sleep(.2)
                        assert read.call(port,prefix+P,headers)[0]==503
                        assert fixture.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' AND query LIKE 'SELECT COALESCE((SELECT value_json FROM app_settings%'")=="1"
                        start=time.monotonic()
                        assert read.call(port,prefix+"/subtitle/knowledge/items?limit=1",headers)[0]==200
                        assert time.monotonic()-start<1
                        async_test.health(port)
                        assert first.result(timeout=8)[0]==500 and second.result(timeout=8)[0]==500
                    assert read.call(port,prefix+P,headers)[0]==200
            for i in (0,2):assert read.call(instances[i][2],"/api/v1"+P,{})[0]==401
            for i in (1,3):
                assert read.call(instances[i][2],P,{})[0]==401
                assert read.call(instances[i][2],P,{"x-videoroll-internal-token":"wrong"})[0]==403
            assert before==snapshot()
            assert (outside/"resource.md").read_text()==OUTSIDE and (alpha/"one.md").read_text()==INSTRUCTIONS
            for instance in reversed(instances): fixture.stop(instance)
            instances.clear()
            # Test executable-relative packaged fallback, never the real
            # release's packaged registry: copy both binaries to a private
            # synthetic release and omit only the builtin root env var.
            bindir=root/"fixture-release"/"bin";bindir.mkdir(parents=True)
            packaged=root/"fixture-release"/"share"/"agent-skills";packaged.mkdir(parents=True)
            skill=make(packaged,"packaged",{"name":"Packaged Fixture","instructions":INSTRUCTIONS})
            extra={"VIDEOROLL_AGENT_SKILLS_DIR":str(user)}
            seed({"rag_agent_user_skills_enabled":False})
            before=snapshot()
            for binary in (fixture.RUST,fixture.C):
                copied=bindir/binary.name;shutil.copy2(binary,copied)
                instances.append(fixture.start(copied,root,db))
                instances.append(read.service(copied,root,db))
            for ri,ci,prefix,headers in ((0,2,"/api/v1",read.API),(1,3,"",read.HEADER)):
                a=read.call(instances[ri][2],prefix+P,headers)
                b=read.call(instances[ci][2],prefix+P,headers)
                assert a==b and a[0]==200 and len(a[1])==1
                assert a[1][0]["name"]=="Packaged Fixture" and a[1][0]["path"]==str(skill)
                assert INSTRUCTIONS not in repr(a)
            assert snapshot()==before
            print("PASS synthetic executable-relative packaged fallback",flush=True)
            print("PASS metadata-only dual-entry registry, toggles/order/shape/resources/Unicode, bounded secure paths, auth/DB and health")
    finally:
        for instance in reversed(instances):fixture.stop(instance)
        if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],check=True,stdout=subprocess.DEVNULL)
if __name__=="__main__":main()
