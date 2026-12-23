"""Dormant C integration using source-defined Rust recovery fixture scenarios.
No Rust worker run, real model, DB, storage checkpoint or production route.
Prior standalone extracted Rust function differentials verify the helpers.
"""
import json,pathlib,os,subprocess,threading
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer

ROOT=pathlib.Path(__file__).resolve().parents[3]
CORE=pathlib.Path(os.environ.get("VIDEOROLL_C_TEST_BINARY",ROOT/"backend/c/.deps/cmake-debug/videoroll-c")).parent/"vr_translation_pipeline_fixture_test"
SOURCES=["alpha resistor 10V","beta capacitor","gamma transistor","delta diode"]
TARGETS=["甲 电阻 10伏","乙 电容","丙 晶体管","丁 二极管"]

class Mock(BaseHTTPRequestHandler):
    def do_POST(self):
        assert self.path=="/v1/chat/completions"
        assert self.headers.get("Authorization")=="Bearer synthetic-model-key"
        payload=json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        inputs=json.loads(payload["messages"][-1]["content"])
        context=json.loads(payload["messages"][-2]["content"])
        repair=isinstance(inputs,dict)
        rows=inputs["repair_rows"] if repair else inputs
        self.server.calls.append(dict(repair=repair,rows=rows,context=context,issues=inputs.get("issues") if repair else None,
                                     stream=payload.get("stream"),thinking=payload.get("enable_thinking"),accept=self.headers.get("Accept")))
        mode=self.server.mode
        status=200
        if mode=="thinking-fallback" and payload.get("enable_thinking") is True:status=400
        if repair and mode in ("partial-denied","hard-denied"):status=401
        if not repair and mode=="split" and len(rows)>2:status=503
        if status!=200:
            raw=json.dumps({"error":{"message":"unknown enable_thinking" if status==400 else "synthetic fixture failure"}}).encode()
        else:
            selected=rows
            if not repair and mode in ("partial-denied","partial-repair") and len(rows)==4:
                selected=[r for r in rows if r["i"] in (0,3)]
            if repair and mode=="partial-repair":selected=rows[:1]
            items=[{"i":r["i"],"text":TARGETS[SOURCES.index(r["source"])]} for r in selected]
            if not repair and mode in ("hard-repair","hard-denied"):
                for item,row in zip(items,selected):
                    if SOURCES.index(row["source"])==0:item["text"]="甲 元件 10伏"
            if not repair and mode=="numeric-warning":
                for item,row in zip(items,selected):
                    if SOURCES.index(row["source"])==0:item["text"]="甲 电阻"
            if mode=="duplicate-split" and not repair and len(rows)>2:
                items=items[:1]+items[:1]
            incomplete=len(items)!=len(rows)
            # Include a bad summary/grounded context in incomplete responses
            # so tests detect accidental learning before full row validation.
            result={"items":items,"updated_summary":"INVALID PARTIAL SUMMARY" if incomplete else "valid summary",
                    "context_update":{"topic":"INVALID PARTIAL TOPIC" if incomplete else "valid topic",
                         "terminology":[{"source":"alpha","target":"甲"},{"source":"resistor","target":"contradictory"}],
                         "characters":[{"name":"gamma","target_name":"丙"},{"name":"hallucinated","target_name":"forbidden"}]}}
            if mode=="thinking-fallback":
                ev={"choices":[{"delta":{"content":json.dumps(result,ensure_ascii=False)},"finish_reason":"stop"}],"usage":{"total_tokens":10}}
                raw=("data: "+json.dumps(ev,ensure_ascii=False)+"\n\ndata: [DONE]\n").encode()
            else:
                raw=json.dumps({"choices":[{"message":{"content":json.dumps(result,ensure_ascii=False)}}],"usage":{"total_tokens":10}},ensure_ascii=False).encode()
        content_type="text/event-stream" if status==200 and mode=="thinking-fallback" else "application/json"
        self.send_response(status);self.send_header("Content-Type",content_type);self.send_header("Content-Length",str(len(raw)));self.end_headers()
        try:self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass
    def log_message(self,*args):pass

def main():
    mock=ThreadingHTTPServer(("127.0.0.1",0),Mock);mock.calls=[]
    thread=threading.Thread(target=mock.serve_forever,daemon=True);thread.start()
    origin=f"http://127.0.0.1:{mock.server_address[1]}/v1/chat/completions"
    def run(mode,checkpoint=None,cancel_after=0,thinking=False):
        mock.mode=mode;mock.calls.clear()
        opt={"checkpoint":json.dumps(checkpoint,ensure_ascii=False) if checkpoint is not None else None,"cancel_after":cancel_after,"thinking":thinking}
        result=json.loads(subprocess.check_output([str(CORE),origin],input=json.dumps(opt),text=True,timeout=20))
        calls=list(mock.calls)
        assert result["attempts"]==len(calls) and result["requests"]<=result["attempts"],(mode,result,calls)
        if not thinking:assert result["requests"]==result["attempts"]
        return result,calls
    def groups(calls):
        return [[SOURCES.index(row["source"]) for row in c["rows"]] for c in calls if not c["repair"]]
    def repairs(calls):
        return [[row["i"] for row in c["rows"]] for c in calls if c["repair"]]
    try:
        result,calls=run("partial-denied")
        assert not result["ok"] and result["error"]=="repair_denied"
        assert result["rows"]==[TARGETS[0],"","",TARGETS[3]] and result["checkpoint"]["update"] is None and result["checkpoint"]["summary"]==""
        assert groups(calls)==[[0,1,2,3]] and repairs(calls)==[[1,2]]
        checkpoint=result["checkpoint"]
        result,calls=run("resume",checkpoint)
        assert result["ok"] and result["rows"]==TARGETS and groups(calls)==[[1,2]] and not repairs(calls)
        ctx=calls[0]["context"]
        assert ctx["context"]["batch"]=={"segment_start":11,"segment_end":12}
        assert [(c["source"],c["applies_to_blocks"]) for c in ctx["translation_constraints"]]==[("capacitor",[1]),("transistor",[2])]
        assert result["checkpoint"]["summary"]=="valid summary" and result["checkpoint"]["update"]["topic"]=="valid topic"
        print("PASS original recovery fixture partial-denied, in-memory checkpoint resume, only missing rows and rebased scope")
        result,calls=run("split")
        assert result["ok"] and result["rows"]==TARGETS and result["width"]==2
        assert groups(calls)==[[0,1,2,3],[0,1],[2,3]] and not repairs(calls)
        assert calls[1]["context"]["context"]["batch"]=={"segment_start":10,"segment_end":11}
        assert calls[2]["context"]["context"]["batch"]=={"segment_start":12,"segment_end":13}
        assert "valid summary"==calls[2]["context"]["context"]["running_summary"]
        assert result["checkpoint"]["update"]["terminology"]==[{"source":"alpha","target":"甲","meaning":""}]
        assert [x["name"] for x in result["checkpoint"]["update"]["characters"]]==["gamma"]
        result,calls=run("duplicate-split")
        assert result["ok"] and result["rows"]==TARGETS and groups(calls)==[[0,1,2,3],[0,1],[2,3]]
        result,calls=run("partial-repair")
        assert result["ok"] and result["rows"]==TARGETS and groups(calls)==[[0,1,2,3],[2]]
        assert repairs(calls)==[[1,2]]
        assert "running_summary" not in calls[2]["context"]["context"]
        assert result["checkpoint"]["summary"]=="valid summary" and result["checkpoint"]["update"]["topic"]=="valid topic"
        assert result["checkpoint"]["update"]["terminology"]==[] # partial summary memory was never accepted
        print("PASS original adaptive split and targeted partial repair fixture, duplicate mapping rejected, no partial memory learning")
        result,calls=run("hard-repair")
        assert result["ok"] and result["rows"]==TARGETS and repairs(calls)==[[0]]
        assert calls[-1]["issues"][0]["type"]=="hard_term_missing"
        result,calls=run("hard-denied")
        assert not result["ok"] and result["error"]=="repair_denied" and repairs(calls)==[[0]]
        result,calls=run("numeric-warning")
        assert result["ok"] and result["rows"][0]=="甲 电阻" and not repairs(calls)
        result,calls=run("split",cancel_after=1)
        assert not result["ok"] and result["error"]=="canceled_before_next_request" and groups(calls)==[[0,1,2,3]]
        assert result["rows"]==[""]*4
        # Stale checkpoint must not suppress any work.
        stale=dict(checkpoint,fingerprint="wrong")
        result,calls=run("resume",stale)
        assert result["ok"] and groups(calls)==[[0,1,2,3]]
        print("PASS quality hard-term repair/blocking, numeric warning no repair, cancellation, stale restore and exactly one observed attempt per mock request")
        result,calls=run("thinking-fallback",thinking=True)
        assert result["ok"] and result["rows"]==TARGETS and result["requests"]==1 and result["attempts"]==2
        assert len(calls)==2 and calls[0]["thinking"] is True and calls[1]["thinking"] is None
        assert all(c["stream"] is True and c["accept"]=="text/event-stream" for c in calls)
        assert groups(calls)==[[0,1,2,3],[0,1,2,3]]
        print("PASS integrated thinking SSE fallback counts two distinct observed attempts; no duplicated logical batch")

    finally:
        mock.shutdown();mock.server_close()
if __name__=="__main__":main()
