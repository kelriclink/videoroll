import os
import pathlib
import socket
import socketserver
import ssl
import subprocess
import sys
import threading
import time


ATOM = b'''<feed xmlns="http://www.w3.org/2005/Atom" xmlns:yt="http://www.youtube.com/xml/schemas/2015">
<entry><yt:videoId>fixture0001</yt:videoId><published>2025-01-02T00:00:00Z</published></entry>
<entry><yt:videoId>fixture0001</yt:videoId><published>2025-01-03T00:00:00Z</published></entry>
</feed>'''
CANONICAL = "/feeds/videos.xml?channel_id=fixturechannelA"
PLAYLIST = "/feeds/videos.xml?playlist_id=fixture_playlist_A"


def header(sock):
    # No buffering across the cleartext-to-TLS boundary.
    data = bytearray()
    while len(data) < 16384:
        part = sock.recv(1)
        if not part:
            if not data:
                raise EOFError("peer closed before request")
            break
        data += part
        if data.endswith(b"\r\n\r\n"):
            return bytes(data)
    raise AssertionError("incomplete request")


class Proxy(socketserver.BaseRequestHandler):
    def handle(self):
        proxy = self.server
        mode = proxy.mode
        proxy.modes.append(mode)
        try:
            self.request.settimeout(3)
            tunnel = header(self.request)
            assert tunnel.splitlines()[0] == b"CONNECT www.youtube.com:443 HTTP/1.1", tunnel
            assert b"proxy-authorization:" not in tunnel.lower(), tunnel
            if mode == "proxy-error":
                self.request.sendall(b"HTTP/1.1 502 No\r\nContent-Length: 0\r\n\r\n")
                return
            self.request.sendall(b"HTTP/1.1 200 Connection Established\r\n\r\n")
            context = proxy.contexts.get(mode, proxy.contexts["trusted"])
            try:
                stream = context.wrap_socket(self.request, server_side=True)
            except (ssl.SSLError, BrokenPipeError, ConnectionResetError):
                if mode not in {"wrong-host", "untrusted"}:
                    raise
                return
            with stream:
                try:
                    request = header(stream)
                except (EOFError, ssl.SSLError, BrokenPipeError, ConnectionResetError):
                    if mode not in {"wrong-host", "untrusted"}:
                        raise
                    return
                assert mode not in {"wrong-host", "untrusted"}, "certificate verification did not hold"
                path = PLAYLIST if mode == "playlist" else CANONICAL
                assert request.splitlines()[0] == f"GET {path} HTTP/1.1".encode(), request
                assert b"\r\nhost: www.youtube.com\r\n" in request.lower(), request
                assert b"\r\naccept-encoding: identity\r\n" in request.lower(), request
                assert b"cookie:" not in request.lower() and b"authorization:" not in request.lower(), request
                proxy.origins.append(mode)
                if mode == "origin-error":
                    stream.sendall(b"HTTP/1.1 503 Failed\r\nContent-Length: 0\r\n\r\n")
                elif mode == "no-content":
                    stream.sendall(b"HTTP/1.1 204 No Content\r\n\r\n")
                elif mode in {"other-success", "partial", "empty-atom", "encoded", "close-framed"}:
                    body = b'<feed xmlns="http://www.w3.org/2005/Atom"/>' if mode == "empty-atom" else ATOM
                    status = {"other-success": "201 Created", "partial": "206 Partial Content"}.get(mode, "200 OK")
                    fields = "" if mode == "close-framed" else f"Content-Length: {len(body)}\r\n"
                    if mode == "encoded":
                        fields += "Content-Encoding: gzip\r\n"
                    stream.sendall(f"HTTP/1.1 {status}\r\n{fields}\r\n".encode() + body)
                elif mode == "redirect":
                    stream.sendall(b"HTTP/1.1 302 Redirect\r\nContent-Length: 0\r\n"
                                   b"Location: https://redirect.invalid/\r\n\r\n")
                elif mode == "header-size":
                    stream.sendall(b"HTTP/1.1 200 OK\r\nX-Mock: " + b"x" * 33000 + b"\r\n\r\n")
                elif mode == "header-count":
                    stream.sendall(b"HTTP/1.1 200 OK\r\n" + (b"X-Mock: 1\r\n" * 257) + b"\r\n")
                elif mode == "body-size":
                    stream.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2097153\r\n\r\n")
                elif mode in {"chunk-size", "chunked"}:
                    stream.sendall(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n")
                    if mode == "chunked":
                        for chunk in (ATOM[:50], ATOM[50:]):
                            stream.sendall(f"{len(chunk):x}\r\n".encode() + chunk + b"\r\n")
                        stream.sendall(b"0\r\n\r\n")
                    else:
                        stream.sendall(b"200001\r\n")
                        body = b"x" * 65536
                        for _ in range(32):
                            stream.sendall(body)
                        stream.sendall(b"x\r\n0\r\n\r\n")
                elif mode == "ambiguous":
                    stream.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"
                                   b"Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n")
                elif mode == "duplicate-length":
                    stream.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nContent-Length: 1\r\n\r\nx")
                elif mode == "truncated":
                    stream.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 900\r\n\r\n" + ATOM)
                elif mode in {"timeout", "cancel"}:
                    stream.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 900\r\n\r\n" + ATOM)
                    time.sleep(9 if mode == "timeout" else 3)
                else:
                    body = b"not XML" if mode == "bad-xml" else ATOM
                    stream.sendall(f"HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n".encode() + body)
        except (BrokenPipeError, ConnectionResetError, ssl.SSLEOFError):
            if mode != "chunk-size":
                raise


class LocalProxy(socketserver.ThreadingTCPServer):
    daemon_threads = True
    def handle_error(self, request, client_address):
        self.errors.append((self.mode, sys.exc_info()[1]))


def main():
    exe, directory, parent_net, parent_mnt = sys.argv[1:]
    assert os.readlink("/proc/self/ns/net") != parent_net
    assert os.readlink("/proc/self/ns/mnt") != parent_mnt
    assert {name for _, name in socket.if_nameindex()} == {"lo"}
    with LocalProxy(("127.0.0.1", 0), Proxy) as server:
        server.contexts = {}
        server.modes, server.origins, server.errors = [], [], []
        for mode in ("trusted", "wrong-host", "untrusted"):
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(pathlib.Path(directory, mode + ".crt"), pathlib.Path(directory, mode + ".key"))
            server.contexts[mode] = context
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        hold_before_wire = ("rejected-settings", "foreign-target", "wrong-id", "unterminated-target", "flat", "pre-cancel")
        wire = ("channel", "playlist", "chunked", "other-success", "empty-atom", "no-content", "partial",
                "encoded", "close-framed", "origin-error", "bad-xml", "redirect", "header-size", "header-count",
                "body-size", "chunk-size", "ambiguous", "duplicate-length", "truncated", "proxy-error",
                "wrong-host", "untrusted", "timeout", "cancel")
        try:
            env = os.environ | {"http_proxy": "http://127.0.0.1:1", "https_proxy": "http://127.0.0.1:1",
                                "all_proxy": "http://127.0.0.1:1", "no_proxy": "*"}
            for mode in hold_before_wire + wire:
                server.mode = mode
                subprocess.run([exe, str(server.server_address[1]), mode], env=env, check=True, timeout=12)
            assert not server.errors, server.errors
            assert server.modes == list(wire), server.modes
            assert server.origins == [m for m in wire if m not in {"wrong-host", "untrusted", "proxy-error"}], server.origins
        finally:
            server.shutdown()
            thread.join()
    print("PASS subscription_rss_provider: isolated CONNECT/TLS, settings precedence, Atom dedupe, target/limits/cancel hold")


if __name__ == "__main__":
    main()
