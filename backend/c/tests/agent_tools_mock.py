"""Run only with a disposable pgvector database (postgres/videoroll_test) on loopback."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json, os, subprocess, sys, threading, urllib.parse

calls = []
class Mock(BaseHTTPRequestHandler):
    def do_GET(self):
        u = urllib.parse.urlsplit(self.path)
        q = dict(urllib.parse.parse_qsl(u.query))
        calls.append(u.path)
        if u.path == '/w/api.php':
            assert not self.headers.get('Authorization')
            assert q == dict(action='query', generator='search', gsrsearch='Rust C++', gsrnamespace='0', gsrlimit='3', prop='extracts', exintro='1', explaintext='1', exchars='1200', exlimit='3', format='json', formatversion='2')
            rows = [dict(pageid=i, ns=ns, index=rank, title='title', extract='A  text') for i,ns,rank in [(44,0,2),(11,0,1),(11,0,3),(12,1,4)]]
            payload = {'query':{'pages':rows}}
        else:
            assert self.headers.get('Authorization') == 'Bearer test-key'
            if q['q'] == 'rate':
                self.send_response(429); self.send_header('Retry-After','10'); self.end_headers();return
            assert q == dict(q='Rust C++',format='json')
            if len(calls)==1:
                self.send_error(503); return
            payload = {'results':[dict(url=url,content='evidence') for url in ('file:///x','https://user:pass@example.com/','https://example.org/page')]}
        self.send_response(200);self.end_headers();self.wfile.write(json.dumps(payload).encode())

with ThreadingHTTPServer(('127.0.0.1',0), Mock) as server:
    base = 'http://127.0.0.1:%d' % server.server_port
    threading.Thread(target=server.serve_forever, daemon=True).start()
    subprocess.run([sys.argv[1],sys.argv[2],base+'/search'],check=True,env=dict(os.environ,VIDEOROLL_V2_TEST_WIKI_ENDPOINT=base+'/w/api.php',VIDEOROLL_V2_ALLOW_TEST_WIKI_LOOPBACK='true'))
    assert calls == ['/search']*3+['/w/api.php','/search'],calls
    server.shutdown()
