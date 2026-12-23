#!/usr/bin/env python3
"""Dormant regular-fd TMX/TBX stream vs actual extracted Rust parser.

No production files, provider, route or SQL. Original Rust XML DOM validates
the whole document before emitting; C distinguishes late malformed rollback.
"""
import json, os, pathlib, subprocess, tempfile
import dictionary_import_stream_differential as streams

C=streams.C
ROOT=streams.ROOT
LIMIT=64*1024*1024
def native(path,mode,stop="none",source="en",target="zh",domain="test"):
    return [str(C),"stream-xml",mode,source,target,domain,str(path),stop]
def output(path,mode,stop="none",source="en",target="zh"):
    out=subprocess.check_output(native(path,mode,stop,source,target),text=True,timeout=30).splitlines()
    return [json.loads(x) for x in out[:-1]],out[-1]
def compare(oracle,path,mode,expected,source="en",target="zh"):
    args=[mode,source,target,"test",str(path)]
    r=subprocess.Popen([str(oracle),*args],stdout=subprocess.PIPE,text=True)
    c=subprocess.Popen(native(path,mode,source=source,target=target),stdout=subprocess.PIPE,text=True)
    rows=0
    try:
        while True:
            a=r.stdout.readline();b=c.stdout.readline()
            assert a and b,(mode,rows,a[:200],b[:200])
            if a.startswith(("END:","ERR:")):
                assert a==b==f"END:{expected}\n",(mode,rows,a,b)
                break
            assert json.loads(a)==json.loads(b),(mode,rows,a[:400],b[:400]);rows+=1
        assert not r.stdout.read() and not c.stdout.read()
        assert r.wait(timeout=30)==c.wait(timeout=30)==0
    finally:
        for proc in (r,c):
            if proc.poll() is None:proc.kill();proc.wait()
    assert rows==expected
    return rows
def oracle_result(oracle,path,mode):
    return subprocess.check_output([str(oracle),mode,"en","zh","test",str(path)],text=True,timeout=30).splitlines()
def main():
    with tempfile.TemporaryDirectory(prefix="vr-xml-stream-") as tmp:
        p=pathlib.Path(tmp);(p/"src").mkdir();src=streams.source()
        original=(ROOT/"rust/src/subtitle_dictionary_parse_v1.rs").read_text()
        xml=original[original.index("fn xml_lang"):original.index("pub fn parse(")]
        src=src.replace("fn main(){",xml+"\nfn main(){",1)
        src=src.replace('else{parse_jsonl(path,&defaults,&tx)};',
                        'else if args[1]=="tmx"||args[1]=="tbx"{parse_xml(path,&args[1],&defaults,&tx)}else{parse_jsonl(path,&defaults,&tx)};')
        (p/"src/main.rs").write_text(src)
        (p/"Cargo.toml").write_text('[package]\nname="dictionary-xml-oracle"\nversion="0.0.0"\nedition="2021"\n'
          '[dependencies]\nserde={version="=1.0.229",features=["derive"]}\nserde_json="=1.0.154"\ncsv="=1.4.0"\nroxmltree="=0.20.0"\n')
        env=dict(os.environ,CARGO_NET_OFFLINE="true",CARGO_BUILD_JOBS="1",CARGO_TARGET_DIR=str(p/"target"))
        subprocess.run(["cargo","build","--offline","--jobs","1","--quiet"],cwd=p,env=env,check=True,timeout=180)
        oracle=p/"target/debug/dictionary-xml-oracle";f=p/"archive.xml";cases=rows=0
        def exact(raw,mode,n,source="en",target="zh"):
            nonlocal cases,rows
            f.write_bytes(raw.encode() if isinstance(raw,str) else raw)
            rows+=compare(oracle,f,mode,n,source,target);cases+=1
        for mode,concept,group,term in (("tmx","tu","tuv","seg"),("tbx","conceptEntry","langSet","term")):
            def g(lang,*strings):
                return f'<{group} xml:lang="{lang}">'+''.join(f'<{term}>{x}</{term}>' for x in strings)+f'</{group}>'
            def concept_xml(*groups):
                return f'<{concept}>'+''.join(groups)+f'</{concept}>'
            pair=concept_xml(g("en","one"),g("zh","一"))
            exact("<root/>",mode,0)
            exact(pair,mode,1)
            exact("<root>"+pair+pair+"</root>",mode,2)
            exact(concept_xml(g(" fr ","other"),g("en","one"),g("zh","一")),mode,1)
            exact(concept_xml(g("fr","other"),g("zh","一")),mode,1,source="")
            exact(concept_xml(g("en","one","two"),g("zh","一","二")),mode,1 if mode=="tmx" else 2)
            # Original ancestor sees nested groups, then nested concept emits again.
            exact(concept_xml(g("en","outer"),g("zh","外"),concept_xml(g("en","inner"),g("zh","内"))),mode,3)
            exact(concept_xml(g("en","a <b> b </b>c<![CDATA[ on ]]><!-- c -->end<?pi x?>tail"),g("zh","x &amp; y &#x1f980;")),mode,1)
            exact(concept_xml(g("en","x"),g("zh","z")) .replace("<"+concept, "<n:"+concept).replace("</"+concept, "</n:"+concept)
                .replace("<n:"+concept, '<n:'+concept+' xmlns:n="urn:concept"',1),mode,1)
            exact(f'<root xmlns:n="urn:n" xmlns:l="urn:l"><n:{concept.upper()}><n:{group.upper()} l:lang="en"><n:{term.upper()}>A</n:{term.upper()}></n:{group.upper()}><n:{group.upper()} xml:lang="zh"><n:{term.upper()}>B</n:{term.upper()}></n:{group.upper()}></n:{concept.upper()}></root>',mode,1)
            exact("\ufeff<?xml version=\"1.0\" encoding=\"UTF-8\"?>"+pair,mode,1)
            exact('<?xml version="1.0" encoding="ISO-8859-1"?>'+concept_xml(g("en","é"),g("zh","中文")),mode,1)
            # UTF-8 scalar and entity/markup at 64KiB seam.
            prefix=("<root>"+f'<{concept}><{group} xml:lang="en"><{term}>').encode()
            tail=(f'</{term}></{group}>'+g("zh","译文")+f'</{concept}></root>').encode()
            exact(prefix+b" "*(65535-len(prefix))+"🦀".encode()+b"&amp;"+tail,mode,1)
            exact(prefix+b" "*(65534-len(prefix))+b"&amp;"+tail,mode,1)
            exact(prefix+b" "*(65534-len(prefix))+b"<b>x</b>"+tail,mode,1)
            # Large actual 20,000 distinct rows, beyond old 16,384 aggregate.
            with f.open("wb") as out:
                out.write(b"<root>")
                for i in range(20000):out.write(concept_xml(g("en",f"x{i}"),g("zh","译文"+"z"*100)).encode())
                out.write(b"</root>")
            assert f.stat().st_size>2*1024*1024
            rows+=compare(oracle,f,mode,20000);cases+=1
            # Original validates entire DOM before it emits. C emits first valid
            # concept then errors; receiver must discard/rollback all.
            for suffix in (b"<bad>",b"\xff",b"<bad></wrong>"):
                f.write_bytes(b"<root>"+pair.encode()+b" "*(70*1024)+suffix)
                rr=oracle_result(oracle,f,mode);assert len(rr)==1 and rr[0].startswith("ERR:"),rr
                got,end=output(f,mode)
                assert len(got)==1 and end.startswith("ERR:"),(mode,end,len(got))
            for raw in (b"<!DOCTYPE root SYSTEM 'file:///nonexistent'><root/>",
                        b"<!DOCTYPE root [<!ENTITY e 'x'>]><root>&e;</root>"):
                f.write_bytes(raw)
                got,end=output(f,mode)
                assert not got and "DTD is forbidden" in end,(mode,end)
            f.write_bytes(("<root>"+pair+pair+"</root>").encode())
            for modeflag,expected in [("pre_cancel",0),("cancel:1",1),("close:1",1)]:
                got,end=output(f,mode,modeflag)
                assert len(got)==expected and end.startswith("ERR:"),(mode,modeflag,len(got),end)
            got,end=output(f,mode,"mutate")
            assert len(got)==2 and "changed during parsing" in end,(mode,end)
            # Deep/over-budget outer concept, ordinary comments ignored.
            f.write_bytes(("<root>"+"<x>"*128+"</x>"*128+"</root>").encode())
            assert "depth" in output(f,mode)[1]
            f.write_bytes(concept_xml(g("en","x"*(4*1024*1024)),g("zh","y")).encode())
            assert "text budget" in output(f,mode)[1]
            f.write_bytes((f'<{concept}>'+"<x/>"*65536+f'</{concept}>').encode())
            assert "event budget" in output(f,mode)[1]
            f.write_bytes(b'<root huge="'+b"x"*(17*1024*1024)+b'"/>')
            assert "heap budget" in output(f,mode)[1]
            f.write_bytes(b'\xff\xfe<\x00r\x00/\x00>\x00')
            assert "UTF-8" in output(f,mode)[1]
        # Actual exact 64MiB UTF-8 document, then original overlimit +1. No
        # aggregate C buffer; large ignored XML text outside concepts.
        with f.open("wb") as out:
            out.write(b"<root>")
            left=LIMIT-len(b"<root></root>")
            while left:
                n=min(left,65536);out.write(b" "*n);left-=n
            out.write(b"</root>")
        rows+=compare(oracle,f,"tmx",0);cases+=1
        with f.open("ab") as out:out.write(b" ")
        rr=oracle_result(oracle,f,"tmx")
        assert rr==["ERR:XML dictionary exceeds 64 MiB safe parsing limit"],rr
        assert output(f,"tmx")==([],rr[0])
        fifo=p/"fifo";os.mkfifo(fifo)
        assert "regular archive fd" in output(fifo,"tmx")[1]
        print(f"PASS {cases} exact extracted Rust/C XML archives, {rows} rows; 64MiB exact/+1, namespace/nested preorder/chunks, late errors/rollback obligation, DTD/UTF8/depth/text/event/heap budgets, cancellation/fd identity")
if __name__=="__main__":main()
