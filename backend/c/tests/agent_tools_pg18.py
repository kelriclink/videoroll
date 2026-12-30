"""Full migration + default HTTP transport + live Rust revision-7 fingerprint comparison."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[3]
BUILD = Path(sys.argv[1]).resolve()
DATA = dict(rag=dict(research_blocking=True, max_research_steps=4, max_web_searches=2),
            original=dict(enabled=False, domain='', top_k=5, min_score=0.25),
            base=dict(prompt='base', digest='sha', evidence_ids=[]),
            cues=[dict(text='PCB and Rust')], known=[], glossary={})
TASK = '00000000-0000-4000-8000-000000000001'
ITEM = '00000000-0000-4000-8000-000000000007'
SEED = f"""
INSERT INTO tasks(id,source_type,source_license,status,runtime_owner)
VALUES('{TASK}','local','own','downloaded','rust');
INSERT INTO pipeline_runs(id,task_id,workflow_name,generation,current_stage,engine,state)
VALUES('00000000-0000-4000-8000-000000000002','{TASK}','fixture',1,'subtitle','rust-v2','running');
INSERT INTO operation_inbox(id,operation_key,workflow_id,task_id,generation,stage,runtime_engine,status,lease_token,lease_until,result_json)
VALUES('00000000-0000-4000-8000-000000000004','fixture','00000000-0000-4000-8000-000000000002','{TASK}',1,
'subtitle','rust-v2','running','00000000-0000-4000-8000-000000000005',now()+interval '10 minutes','{{}}');
INSERT INTO translation_knowledge_items(id,created_by,native_collection,native_scope,native_kind,native_keywords,title,content,confidence)
VALUES('{ITEM}','rust-v2','fixture','global','term','[]','PCB','source "document" 与 Rust',1);
"""


class Provider(BaseHTTPRequestHandler):
    def do_POST(self):
        assert self.path == '/v1/chat/completions'
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert body['model'] == 'fixture' and body['max_tokens'] == 1200
        messages = body['messages']
        calls.append(messages)
        if mode == 'serial':
            if len(calls) == 1:
                action = dict(action='search_knowledge', query='PCB')
            else:
                assert 'document' in messages[-1]['content']
                action = dict(action='finish', summary='ok', terms=[dict(source='PCB', target='电路板')])
        else:
            msg = json.loads(messages[1]['content'])
            if 'local_context' in msg:
                action = dict(terms=[dict(term=t, category=c, scope='global', need_rag=True)
                                     for t,c in [('Rust','proper_noun'),('PCB','acronym')]])
            elif 'evidence' in msg:
                action = dict(supported=True, context_consistent=True, should_write=False,
                              confidence=0.9, reason='fixture', evidence_ids=[ITEM])
            elif '"Rust"' in messages[1]['content'] and msg['additional_lookup_allowed']:
                action = dict(action='search_knowledge', query='Rust compiler')
            else:
                action = dict(action='finish', target='Rust 语言' if '"Rust"' in messages[1]['content'] else '电路板')
        data = json.dumps(dict(choices=[dict(message=dict(content=json.dumps(action)))],
                               usage=dict(prompt_tokens=10, completion_tokens=5, total_tokens=15))).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def sql(text):
    return sp.check_output(['docker','exec','-i',container,'psql','-XqAt','-1','-v','ON_ERROR_STOP=1',
                            '-U','postgres','videoroll_test'], text=True, input='SET client_min_messages=warning;\n'+text).strip()


def oracle(tmp):
    # Compile the actual serialization expression and credential identity from this checkout.
    agent = (ROOT/'rust/src/agent.rs').read_text()
    cache = (ROOT/'rust/src/agent_provider_cache.rs').read_text()
    identity = cache.split('pub(super) fn identity',1)[1].split('\n}',1)[0]
    expression = agent.split('let fingerprint = hex::encode(Sha256::digest(',1)[1].split('.map_err',1)[0]
    (tmp/'Cargo.toml').write_text('''[package]
name="agent-tools-oracle"
version="0.1.0"
edition="2021"
[dependencies]
hex="0.4"
sha2="0.10"
serde_json="1"
''')
    (tmp/'src').mkdir()
    (tmp/'src/main.rs').write_text('''use serde_json::{Value,json}; use sha2::{Sha256,Digest};
mod provider_cache { use super::*; pub fn identity''' + identity + '''
}}
struct Provider {endpoint:String, api_key:Option<String>, model:String, api_type:String,
                context_window:Option<u64>, max_output_tokens:Option<u64>}
struct Original {enabled:bool,domain:String,top_k:u64,min_score:f64}
struct Task {glossary:Value,parallelism:u64,gate:bool,target_lang:String,timeout_seconds:u64}
struct Query {query:String}
struct Initial {digest:Value,evidence_ids:Value}
fn main(){
 let args:Vec<_>=std::env::args().collect();
 let revision:Value=serde_json::from_str(&args[1]).unwrap();
 let provider=Provider{endpoint:args[2].clone(),api_key:None,model:"fixture".into(),api_type:"openai".into(),context_window:None,max_output_tokens:None};
 let data:Value=serde_json::from_str(&args[3]).unwrap(); let settings=&data["rag"];
 let original=Original{enabled:false,domain:String::new(),top_k:5,min_score:0.25};
 let gate=args[4]=="parallel";
 let task=Task{glossary:data["glossary"].clone(),parallelism:if gate{2}else{1},gate,target_lang:"zh".into(),timeout_seconds:60};
 let initial=Initial{digest:data["base"]["digest"].clone(),evidence_ids:data["base"]["evidence_ids"].clone()};
 let query=Query{query:"PCB".into()}; let source="PCB and Rust\\nPCB and Rust";
 let bytes=''' + expression.replace('settings.research_provider_id','settings["research_provider_id"]').replace('settings.research_model_id','settings["research_model_id"]') + '''.unwrap();
 println!("{}",hex::encode(Sha256::digest(bytes)));
}''')
    sp.run(['cargo','build','--offline','-q'],cwd=tmp,check=True)
    return tmp/'target/debug/agent-tools-oracle', agent.split('async fn corpus_revision(',1)[1].split('query_scalar("',1)[1].split('")',1)[0]


def budget():
    sql("""UPDATE pipeline_runs SET research_state='running',
        research_run_id='00000000-0000-4000-8000-000000000003',
        research_plan=jsonb_build_object('fingerprint',repeat('a',64),'token_limit',100,
        'token_reserved',0,'deadline_ms',(extract(epoch from clock_timestamp())*1000)::bigint+60000)""")
    usage = [dict(prompt_tokens=30, completion_tokens=25), dict(input_tokens=1, output_tokens=2)]
    sp.run([BUILD/'vr_agent_tools_runtime', port, str(server.server_port), json.dumps(usage), 'budget'], check=True)
    plan = json.loads(sql('select research_plan from pipeline_runs'))
    assert plan['model_requests_reserved'] == plan['model_requests_observed'] == 2
    assert plan['token_reserved'] == 105 and plan['observed_total_tokens'] == 58
    print('PASS 100 -> 105, no refund, request count guard')


def check():
    contexts = sp.check_output([BUILD/'vr_agent_tools_runtime',port,str(server.server_port),json.dumps(DATA),mode],text=True)
    first, cached = map(json.loads,contexts.splitlines())
    assert first == cached and len(first['digest']) == 64 and '电路板' in first['prompt'], first
    plan = json.loads(sql('select research_plan from pipeline_runs where research_state=\'succeeded\''))
    revision = sql(f"PREPARE corpus(uuid,text,bool,text,text) AS {query}; EXECUTE corpus('{TASK}','fixture',false,'zh','');")
    assert json.loads(revision)[0] == 1
    endpoint = f'http://127.0.0.1:{server.server_port}/v1/chat/completions'
    expected = sp.check_output([rust,revision,endpoint,json.dumps(DATA),mode],text=True).strip()
    assert expected == plan['fingerprint'], (expected,plan['fingerprint'])
    print(mode,'Rust=C',revision,expected,flush=True)
    assert len(calls) == (2 if mode == "serial" else 4)
    assert plan['model_requests_reserved'] == plan['model_requests_observed'] == len(calls)
    assert plan['observed_total_tokens'] == 15*len(calls) < plan['token_reserved']
    if mode == 'serial':
        cp = plan['serial_checkpoint']
        assert cp['knowledge_calls'] == 1 and cp['model_calls'] == 2 and cp['pending'] is None
        assert sql("select research_evidence#>>'{knowledge,0,id}' from pipeline_runs") == ITEM
    else:
        assert 'Rust 语言' in first['prompt']
        assert sql("select count(*) from translation_agent_runs where status='succeeded'") == '3'
        assert sql("select checkpoint->>'knowledge_calls' from translation_agent_runs where agent_type='rag_master'") == '3'
    print(mode,len(calls),'requests, reserved',plan['token_reserved'],'observed',plan['observed_total_tokens'])


with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(('127.0.0.1',0),Provider) as server:
    rust,query = oracle(Path(tmp))
    threading.Thread(target=server.serve_forever,daemon=True).start()
    container = sp.check_output(['docker','run','--rm','-d','-p','127.0.0.1::5432','-e','POSTGRES_PASSWORD=fixture',
                                 '-e','POSTGRES_DB=videoroll_test','pgvector/pgvector:pg18'],text=True).strip()
    try:
        port = sp.check_output(['docker','port',container,'5432/tcp'],text=True).strip().split(':')[-1]
        sp.run(['docker','exec',container,'sh','-c','until pg_isready -h 127.0.0.1 -U postgres; do sleep .2; done'],check=True,timeout=30)
        for path in [ROOT/'rust/tests/bootstrap_legacy_for_integration.sql', *sorted((ROOT/'rust/migrations').glob('*.sql'))]:
            sql(path.read_text())
        sp.run([sys.executable,Path(__file__).with_name('agent_tools_mock.py'),BUILD/'vr_agent_tools_test',port],
               env=dict(os.environ,PGPASSWORD='fixture'),check=True)
        sql(SEED)
        for mode in ['serial','parallel']:
            calls = []
            sql('update pipeline_runs set research_plan=null,research_state=null,research_run_id=null')
            check()
        budget()
    finally:
        sp.run(['docker','rm','-f',container],check=True)
        server.shutdown()
