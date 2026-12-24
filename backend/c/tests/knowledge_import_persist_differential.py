#!/usr/bin/env python3
"""Actual original no-key import vs test-only C per-row commit coordinator.

Private network namespace, disposable PG Unix socket, no actual provider,
credential or model. Only already-parsed JSON rows enter the C glue.
"""
import argparse
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile

import source_recovery_differential as fixture
from bilibili_p2_admission_differential import init
from manual_publish_admission_differential import stop_trace
from youtube_cached_receipt_differential import start_traced
import subtitle_dictionary_differential as read
from subtitle_knowledge_import_validate_differential import upload,MIME,P
from subtitle_knowledge_validate_differential import post

C=fixture.ROOT/"backend/c/.deps/cmake-debug/vr_knowledge_import_persist_fixture"
LANG="zh-CN"
DOMAIN="PCB"
CONFIG={"rag_embedding_provider":"openai","rag_embedding_model":"synthetic-never-run",
        "rag_embedding_openai":{"base_url":"http://127.0.0.1:1/v1"}}


def js(v):
    return fixture.literal(json.dumps(v,ensure_ascii=False))+"::jsonb"


def rows():
    return json.loads(fixture.sql("SELECT COALESCE(jsonb_agg(to_jsonb(k) ORDER BY id),'[]') FROM translation_knowledge_items k"))


def readonly():
    return fixture.sql("""SELECT jsonb_build_object(
        'settings',(SELECT md5(coalesce(jsonb_agg(to_jsonb(a) ORDER BY key)::text,'[]')) FROM app_settings a),
        'usage',(SELECT md5(coalesce(jsonb_agg(to_jsonb(a) ORDER BY id)::text,'[]')) FROM ai_usage_events a),
        'dictionary',(SELECT md5(coalesce(jsonb_agg(to_jsonb(e) ORDER BY id)::text,'[]')) FROM translation_dictionary_entries e),
        'sources',(SELECT md5(coalesce(jsonb_agg(to_jsonb(s) ORDER BY id)::text,'[]')) FROM translation_dictionary_sources s))::text""")


def trace(tracefile,binary,root):
    lines=tracefile.read_text(errors="replace").splitlines()
    execs=[l for l in lines if "execve(" in l or "execveat(" in l]
    assert len(execs)==1 and str(binary) in execs[0],execs
    conns=[l for l in lines if "connect(" in l]
    assert conns and all(("AF_UNIX" in l and f'sun_path="{root}/pg/.s.PGSQL.5432"' in l) or
        ("AF_UNIX" in l and 'sun_path="/var/run/nscd/socket"' in l and "= -1 ENOENT" in l) for l in conns),conns


def sequence(call):
    """Separate synthetic dataset, receipt ID pattern and full durable DTO."""
    fixture.sql("DELETE FROM translation_knowledge_items")
    labels={}
    observed=[]
    def capture(receipt):
        for ident in receipt["ids"]:
            labels.setdefault(ident,len(labels))
        data=[]
        for row in rows():
            ident=row["id"];assert ident in labels
            assert row["created_at"] and row["updated_at"] and row["last_verified_at"]
            projected={k:v for k,v in row.items() if k not in ("id","created_at","updated_at","last_verified_at")}
            data.append((labels[ident],projected))
        observed.append(({**receipt,"ids":[labels[i] for i in receipt["ids"]]},sorted(data,key=lambda v:v[0])))
    def run(items):
        before=readonly()
        reply=call(items)
        assert reply["status"]==200,reply
        assert readonly()==before
        capture(reply["body"])
        return reply["body"]
    first=run([{"term":" GPU_Trace ","translation":"first","aliases":"x| y ; x"}])
    assert first["parsed"]==first["imported"]==1 and first["failed"]==first["skipped"]==0
    ident=first["ids"][0]
    initial=rows()[0]
    assert initial["aliases"]==["x","y","x"] and initial["embedding"] is None
    fixture.sql(f"UPDATE translation_knowledge_items SET embedding='[1,2,3]'::vector,embedding_model='fixture:model',embedding_text_hash='abc',usage_count=9 WHERE id='{ident}'")
    items=[
        {"term":"GPU TRACE","translation":"second","aliases":[" x ","","x"],"confidence":0.4},
        {"item_type":"document","title":"cannot embed"},
        {"term":"  "},
        17,
        {"term":"gpu-trace","translation":"third","aliases":"r | r ; q","sources":[{"synthetic":True,"nested":{"x":1}}]},
        {"term":"other","translation":"ok","confidence":"0.8"},
        {"term":"other","translation":"ok","sources":[1]},
        {"item_type":"unknown"},
        {"term":"another","translation":"fresh"},
        {"term":" --__ ","translation":"empty normalized"},
        {"term":" --__ ","translation":"empty normalized"},
        {"term":"gpu trace","translation":"separate domain","domain":"other"},
    ]
    mixed=run(items)
    assert mixed["parsed"]==11 and mixed["imported"]==6 and mixed["failed"]==4 and mixed["skipped"]==1,mixed
    assert mixed["ids"][:2]==[ident,ident] and len(set(mixed["ids"][2:]))==4
    assert mixed["errors"]==[
        {"row":"2","error":"stage is not available: OpenAI embedding API key is not set"},
        {"row":"5","error":"invalid input: knowledge import item schema invalid"},
        {"row":"6","error":"invalid input: sources must contain objects"},
        {"row":"7","error":"invalid input: item_type must be term or document"}],mixed
    data={r["id"]:r for r in rows()}
    updated=data[ident]
    assert updated["created_at"]==initial["created_at"]
    assert (updated["translation"],updated["aliases"],updated["sources"],updated["embedding"],
        updated["embedding_model"],updated["embedding_text_hash"],updated["usage_count"])==(
        "third",["r","r","q"],[{"synthetic":True,"nested":{"x":1}}],"[1,2,3]","fixture:model","abc",9)
    assert data[mixed["ids"][3]]["normalized_term"]==data[mixed["ids"][4]]["normalized_term"]==""
    failures=run([{"item_type":"invalid"}]*52+[{"term":"after failures","translation":"committed"}])
    assert failures["parsed"]==53 and failures["failed"]==52 and failures["imported"]==1
    assert len(failures["errors"])==50 and failures["errors"][-1]["row"]=="50"
    assert run([])=={"format":"json","parsed":0,"imported":0,"failed":0,"skipped":0,"ids":[],"errors":[]}
    assert len(rows())==6
    return observed


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--fixture-netns",required=True,action="store_true")
    parser.parse_args()
    links=fixture.sh("ip","-o","link","show").splitlines()
    assert len(links)==1 and "lo:" in links[0] and not fixture.sh("ip","route","show")
    # Only the isolated test namespace's loopback interface is used.
    subprocess.run(["ip","link","set","lo","up"],check=True)
    startup=fixture.env_for
    # Some reusable multipart fixtures override fixture.env_for at import
    # time. Do not chain them here: the original minimal allowlist is
    # explicit and cannot inherit provider credentials from the host.
    def import_env(root,db):
        return {"PATH":os.environ["PATH"],"HOME":str(root),"DATABASE_URL":db,
                "VIDEOROLL_V2_STORAGE_ROOT":str(root),"VIDEOROLL_V2_INTERNAL_TOKEN":fixture.TOKEN,
                "VIDEOROLL_V2_YT_DLP":"/bin/false","VIDEOROLL_V2_WORKERS":"1",
                "VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI":"false","VIDEOROLL_V2_ENABLE_LEGACY_PUBLISH":"false",
                "VIDEOROLL_V2_ENABLE_SAU_PUBLISH":"false","VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP":"false",
                "VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES":"true"}
    fixture.env_for=import_env
    inst=None
    with tempfile.TemporaryDirectory(prefix="vr-knowledge-import-persist-") as tmp:
        root=Path(tmp)
        try:
            db=init(root);marker=secrets.token_hex(16)
            fixture.sql(f"""CREATE TABLE knowledge_import_persist_fixture_marker(marker text PRIMARY KEY);
                INSERT INTO knowledge_import_persist_fixture_marker VALUES('{marker}');
                INSERT INTO app_settings(key,value_json) VALUES('subtitle.translate',{js(CONFIG)})
                ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json;""")
            # Original load_db sees only exact approved synthetic config; no
            # cipher and env_for never inherits an embedding key. Empty-key
            # branch returns before constructing reqwest client. Private
            # namespace has no network route and an unused local port1.
            assert json.loads(fixture.sql("SELECT value_json::text FROM app_settings WHERE key='subtitle.translate'"))==CONFIG
            assert "SUBTITLE_RAG_EMBEDDING_API_KEY" not in fixture.env_for(root,db)
            inst=start_traced(fixture.RUST,root,db,"rust")
            def rust(items):
                assert json.loads(fixture.sql("SELECT value_json::text FROM app_settings WHERE key='subtitle.translate'"))==CONFIG
                payload=json.dumps({"items":items},ensure_ascii=False).encode()
                r=post(inst[2],"/api/v1"+P,read.API,upload(payload,"fixture.json",
                    ("target_lang",LANG.encode(),None),("domain",DOMAIN.encode(),None)),MIME)
                assert r[1]=="application/json",r
                trace(inst[3],fixture.RUST,root)
                return {"status":r[0],"body":r[2]}
            call_count=0
            def native(items,guard=marker,gate="true"):
                nonlocal call_count
                env={"HOME":str(root),"PATH":os.environ["PATH"],"VR_KNOWLEDGE_IMPORT_PERSIST_FIXTURE_DATABASE_URL":db,
                    "VR_KNOWLEDGE_IMPORT_PERSIST_FIXTURE_ROOT":str(root),
                    "VR_KNOWLEDGE_IMPORT_PERSIST_FIXTURE_MARKER":guard,
                    "VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES":gate}
                log=root/f"c-{call_count}.trace";call_count+=1
                proc=subprocess.run(["strace","-f","-qq","-s","256","-e","trace=execve,execveat,connect",
                    "-o",str(log),str(C),"json",LANG,DOMAIN],env=env,text=True,
                    input=json.dumps(items,ensure_ascii=False),capture_output=True,timeout=30)
                trace(log,C,root)
                if guard!=marker:
                    assert proc.returncode==2 and not proc.stdout
                    return None
                assert proc.returncode==0,(proc.returncode,proc.stderr[-500:])
                return json.loads(proc.stdout)
            want=sequence(rust)
            stop_trace(inst);trace(inst[3],fixture.RUST,root);inst=None
            got=sequence(native)
            assert want==got,(want,got)
            # Fixture-only C conservative abort: failure after a confirmed
            # first commit cannot roll it back and later callback must stop.
            fixture.sql("""CREATE FUNCTION fixture_import_fail() RETURNS trigger LANGUAGE plpgsql AS $$
                BEGIN IF NEW.term='fixture explode' THEN RAISE EXCEPTION 'fixture rollback'; END IF; RETURN NEW; END $$;
                CREATE TRIGGER fixture_import_fail BEFORE INSERT ON translation_knowledge_items
                FOR EACH ROW EXECUTE FUNCTION fixture_import_fail();""")
            prior=readonly();before=len(rows())
            assert native([{"term":"fixture prior","translation":"committed"},
                           {"term":"fixture explode","translation":"rollback"},
                           {"term":"fixture later","translation":"must not run"}])=={"status":503,"body":None}
            assert readonly()==prior and len(rows())==before+1
            terms={r["term"] for r in rows()}
            assert "fixture prior" in terms and "fixture explode" not in terms and "fixture later" not in terms
            fixture.sql("DROP TRIGGER fixture_import_fail ON translation_knowledge_items; DROP FUNCTION fixture_import_fail();")
            fixture.sql("UPDATE app_settings SET value_json='{\"rag_embedding_provider\":\"unsupported\"}'::jsonb WHERE key='subtitle.translate'")
            before=rows();prior=readonly()
            assert native([{"term":"unqualified","translation":"held"}])=={"status":503,"body":None}
            assert rows()==before and readonly()==prior
            assert native([{"term":"gate","translation":"held"}],gate="false")=={"status":409,"body":None}
            assert native([{"term":"marker","translation":"held"}],guard="0"*32) is None
            assert rows()==before and readonly()==prior
            print("PASS actual original Rust/C no-key import 4 batches, ordered receipts and durable rows, duplicate/empty dedup, preserved vector/hash/usage, 50-error cap; conservative abort retained prior commit, guard, zero non-PG connects")
        finally:
            if inst:
                stop_trace(inst);trace(inst[3],fixture.RUST,root)
            fixture.env_for=startup
            if fixture.created:subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)


if __name__=="__main__":
    main()
