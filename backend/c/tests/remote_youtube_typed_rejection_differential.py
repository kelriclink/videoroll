#!/usr/bin/env python3
"""Actual public remote POST rejection only; never sends an admissible request."""
import base64
import hashlib
import json
from pathlib import Path
import secrets
import subprocess
import tempfile
from urllib.error import HTTPError
from urllib.request import Request,urlopen

import source_recovery_differential as fixture

PATH="/api/v1/remote/auto/youtube"
TYPED={"detail":"invalid input: remote YouTube request must be valid JSON"}
TOKEN=secrets.token_urlsafe(32)


def seed():
    salt=secrets.token_bytes(16)
    digest=hashlib.pbkdf2_hmac("sha256",TOKEN.encode(),salt,200000,32)
    b64=lambda v:base64.urlsafe_b64encode(v).rstrip(b"=").decode()
    encoded=f"pbkdf2_sha256$200000${b64(salt)}${b64(digest)}"
    fixture.sql("INSERT INTO app_settings(key,value_json,version) VALUES "
                f"('remote.api',jsonb_build_object('token_hash',{fixture.literal(encoded)}::text),1)")


def snapshot():
    return fixture.sql("SELECT jsonb_build_array("
        "(SELECT md5(COALESCE(jsonb_agg(to_jsonb(r) ORDER BY id)::text,'[]')) FROM remote_api_requests r),"
        "(SELECT count(*) FROM tasks),(SELECT count(*) FROM pipeline_runs),"
        "(SELECT count(*) FROM operation_inbox),(SELECT count(*) FROM ingested_videos),"
        "(SELECT md5(value_json::text||version::text) FROM app_settings WHERE key='remote.api'))::text")


def call(port,body,auth=TOKEN,key="malformed-only"):
    headers={"Content-Type":"application/json"}
    if auth is not None:headers["Authorization"]="Bearer "+auth
    if key is not None:headers["Idempotency-Key"]=key
    try:
        r=urlopen(Request(f"http://127.0.0.1:{port}"+PATH,data=body,headers=headers,
                          method="POST"),timeout=20)
    except HTTPError as e:
        r=e
    with r:
        return r.status,json.load(r)


def main():
    instances=[]
    try:
        db=fixture.initialize()
        seed()
        with tempfile.TemporaryDirectory(prefix="vr-remote-typed-reject-") as tmp:
            try:
                for i,binary in enumerate((fixture.RUST,fixture.C)):
                    root=Path(tmp)/str(i)
                    root.mkdir()
                    instances.append(fixture.start(binary,root,db))
                before=snapshot()
                def compare(body,status,expected=None,auth=TOKEN,key="malformed-only"):
                    a,b=[call(instance[2],body,auth,key) for instance in instances]
                    assert a[0]==b[0]==status,(body[:100],a,b)
                    if expected is not None:assert a[1]==b[1]==expected,(body[:100],a,b)
                    assert snapshot()==before,"unexpected intake side effect"
                # All duplicate examples contain invalid URLs even if a parser
                # were to miss the duplicate, preventing any possible intake.
                cases=(b"",b"{}",b"null",b"[null]",b"true",b'{"url":null}',
                       b'{"url":123}',b'{"url":"bad","license":null}',
                       b'{"url":"bad","proof_url":false}',
                       b'{"url":"bad","auto_publish":1}',
                       b'{"url":"bad","url":"bad"}',
                       b'{"url":"bad","u\\u0072l":"bad"}',
                       b'{"url":"bad","license":"own","license":"authorized"}',
                       b'{"url":"bad","proof_url":null,"proof_url":null}',
                       b'{"url":"bad","auto_publish":true,"auto_publish":false}',
                       b'{"url":"bad","license":"invalid","auto_publish":[]}',
                       b'{"url":"bad","license":"invalid","proof_url":{}}',
                       b'{"url\\u0000":"bad"}',b'{"url":"bad"} trailing')
                for body in cases:compare(body,400,TYPED)
                # Valid shape but deliberately invalid semantic preflight.
                compare(b'{"url":"bad","license":"invalid","proof_url":"bad"}',
                        400,{"detail":"invalid input: invalid YouTube license"})
                compare(b'{"url":"bad","proof_url":"bad"}',
                        400,{"detail":"invalid input: invalid URL"})
                compare(b'{"url":"bad","ignored":1,"ignored":2}',
                        400,{"detail":"invalid input: invalid URL"})
                compare(b'{"url":"bad","url\\u0000":"ignored"}',
                        400,{"detail":"invalid input: invalid URL"})
                compare(b'{"url":"https://www.youtube.com/watch?v=fixture0000","proof_url":"bad"}',
                        400,{"detail":"invalid input: invalid proof URL"})
                # Earlier authentication/key/body-limit response details are
                # unchanged in C, verify status, not unrelated legacy wording.
                compare(b"{}",401,auth=None)
                compare(b"{}",401,auth="wrong")
                compare(b"{}",400,key=None)
                compare(b"x"*32769,413)
                print(f"PASS {len(cases)} exact malformed typed rejections, 5 semantic-precedence rejections,"
                      " 4 earlier guard statuses; no ledger/task/workflow/job/ingest/settings changes")
            finally:
                for instance in reversed(instances):fixture.stop(instance)
    finally:
        if fixture.created:
            subprocess.run(["docker","rm","-f","-v",fixture.CONTAINER],
                           check=True,stdout=subprocess.DEVNULL)


if __name__=="__main__":
    main()
