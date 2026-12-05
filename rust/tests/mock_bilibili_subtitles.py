"""Local-only Bilibili native subtitle draft protocol simulator.

AID 101 returns success for CID 201.
AID 102 accepts zh but reports HTTP 503 for CID 202 en; its response is
intentionally ambiguous, so the Rust worker must never retry preSave without
manual evidence. Only disposable tests can access this server.
"""
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

COUNTS = {"view": 0, "upload": 0, "presave_101": 0, "presave_102": 0, "presave_103_203": 0, "presave_103_204": 0, "p2_owner_view": 0, "p2_edit": 0, "p2_edit_ambiguous": 0}


class Handler(BaseHTTPRequestHandler):
    def reply(self, status, data):
        raw=json.dumps(data,ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Type","application/json")
        self.send_header("Content-Length",str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def authorized(self):
        cookie=self.headers.get("Cookie","")
        return "SESSDATA=video-roll-test" in cookie

    def do_GET(self):
        u=urlparse(self.path)
        if u.path=="/__test_state":
            return self.reply(200,COUNTS)
        if not self.authorized():
            return self.reply(403,{"code":-101,"message":"missing test cookie"})
        if u.path=="/x/vupre/web/archive/view":
            aid=parse_qs(u.query).get("aid",[""])[0]
            if aid == "101":
                return self.reply(200,{"code":0,"data":{"archive":{"aid":101},"videos":[{"cid":201}]}})
            if aid in ("34001","34002"):
                COUNTS["p2_owner_view"]+=1
                return self.reply(200,{"code":0,"data":{
                    "archive":{"aid":int(aid),"title":"Original translated title",
                       "copyright":2,"tid":171,"tag":"electronics","desc":"Original source",
                       "topic_id":121,"mission_id":987,
                       "recreate":{"auth":1,"editable":1,"switch":-1},
                       "human_type2":{"id":0,"name":""}},
                    "subtitle":{"allow":False,"lan":"","draft_list":None},
                    "no_disturbance":0,"act_reserve_create":False,
                    "videos":[{"cid":41001,"filename":"p1_video","title":"P1 original","desc":"P1"}]+(
                        [{"cid":41002,"filename":"mock_p2_file","title":"【中配】Mock P2","desc":""}]
                        if aid=="34001" and COUNTS["p2_edit"] else [])
                }})
        if u.path=="/preupload":
            return self.reply(400,{"OK":0,"message":"No real UPOS in mock"})
        if u.path=="/x/web-interface/view":
            COUNTS["view"]+=1
            aid=parse_qs(u.query).get("aid",[""])[0]
            if aid == "101":
                return self.reply(200,{"code":-404})
            if aid in ("102","103"):
                cids={"102":[202],"103":[203,204]}[aid]
                return self.reply(200,{"code":0,"data":{"pages":[
                    {"cid":cid} for cid in cids
                ]}})
        return self.reply(404,{"code":-404})

    def do_POST(self):
        u=urlparse(self.path)
        if not self.authorized():
            return self.reply(403,{"code":-101})
        length=int(self.headers.get("Content-Length","0"))
        if length<2 or length>16*1024*1024:
            return self.reply(400,{"code":-403})
        raw=self.rfile.read(length)
        if u.path=="/x/vu/web/edit":
            try:
                fields=json.loads(raw)
                assert fields["aid"] in (34001,34002)
                assert fields["csrf"]=="1234567890123456"
                assert fields["tid"]==171
                assert fields["tag"]=="electronics"
                assert fields["topic_id"]==121 and fields["mission_id"]==987
                assert fields["recreate"]==-1 and fields["web_os"]==1
                assert "human_type2" not in fields and "limited_free" not in fields
                assert fields["subtitle"]=={"open":1,"lan":""}
                assert fields["act_reserve_create"]==0 and fields["no_disturbance"]==0
                assert fields["videos"]==[
                    {"cid":41001,"filename":"p1_video","title":"P1 original","desc":"P1"},
                    {"cid":41002,"filename":"mock_p2_file","title":"【中配】Mock P2","desc":""}]
            except (AssertionError,ValueError,KeyError):
                return self.reply(400,{"code":-403,"message":"incorrect original P1 preservation"})
            if fields["aid"]==34002:
                COUNTS["p2_edit_ambiguous"]+=1
                return self.reply(503,{"code":-503,"message":"simulated edit timeout"})
            COUNTS["p2_edit"]+=1
            return self.reply(200,{"code":0,"data":{"accepted":True}})
        if u.path=="/x/upload/web/image":
            if (b"bucket" not in raw or b"subtitle" not in raw
                    or b"application/x-subrip" not in raw
                    or b"Hello from a Rust integration test" not in raw):
                return self.reply(400,{"code":-403,"message":"wrong SRT multipart payload"})
            lan = "en" if b'filename="videoroll.en.srt"' in raw else "zh" if b'filename="videoroll.zh.srt"' in raw else None
            if lan is None or (lan=="en" and "译文：".encode() in raw):
                return self.reply(400,{"code":-403,"message":"incorrect track filename or content"})
            COUNTS["upload"]+=1
            return self.reply(200,{"code":0,"data":{"location":f"https://mock.invalid/subtitle.{lan}.srt"}})
        if u.path=="/x/v2/dm/subtitle/draft/preSave":
            params=parse_qs(raw.decode())
            if params.get("type")!=["1"] or params.get("csrf")!=["1234567890123456"]:
                return self.reply(400,{"code":-403,"message":"wrong draft form"})
            try:
                fields=json.loads(params["files"][0])
                assert len(fields)==1 and fields[0]["lan"] in ("zh","en") and fields[0]["subtitle_id"]==0
                lan=fields[0]["lan"]
                assert fields[0]["url"]==f"https://mock.invalid/subtitle.{lan}.srt"
            except (KeyError,ValueError,IndexError,AssertionError):
                return self.reply(400,{"code":-403,"message":"wrong subtitle files"})
            aid=params.get("aid",[""])[0]
            cid=params.get("oid",[""])[0]
            if aid=="101" and cid=="201":
                COUNTS["presave_101"]+=1
                return self.reply(200,{"code":0,"data":{"submitted":True}})
            if aid=="102" and cid=="202":
                COUNTS["presave_102"]+=1
                if lan=="en":
                    return self.reply(503,{"code":-503,"message":"simulated uncertain upstream"})
                return self.reply(200,{"code":0,"data":{"submitted":True}})
            if aid=="103" and cid in ("203","204"):
                COUNTS[f"presave_103_{cid}"]+=1
                return self.reply(200,{"code":0,"data":{"submitted":True}})
        return self.reply(404,{"code":-404})

    def log_message(self,*args):
        pass


if __name__=="__main__":
    ThreadingHTTPServer(("127.0.0.1",18084),Handler).serve_forever()
