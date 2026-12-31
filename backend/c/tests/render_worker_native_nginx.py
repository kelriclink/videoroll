"""Exercise both worker protocol prefixes through a private native gateway."""
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

import source_recovery_differential as f


def probe(root, backend, nginx):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    config = root / "nginx.conf"
    template = (f.ROOT / "deploy/rust-native/nginx.conf").read_text()
    config.write_text(template.replace("/run/videoroll-rust-nginx", str(root))
                      .replace("include /opt/videoroll-rust/current/share/nginx/mime.types;", "")
                      .replace("127.0.0.1:18080", f"127.0.0.1:{backend}")
                      .replace("127.0.0.1:13001", f"127.0.0.1:{port}"))
    args = [nginx, "-p", str(root), "-e", "stderr", "-c", str(config), "-g", "daemon off;"]
    with subprocess.Popen(args) as proc:
        try:
            for _ in range(100):
                assert proc.poll() is None, "nginx startup failed"
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=1):
                        break
                except OSError:
                    time.sleep(.05)
            canonical = "/render-workers/v1/protocol"
            # The legacy and native contracts advertise different lease durations.
            for path in (canonical, "/api" + canonical):
                expected = f.request(backend, path)
                assert expected[0] == 200 and expected[1]["protocol_version"] == 1, expected
                actual = f.request(port, path)
                assert actual == expected, (path, actual, expected)
                print("PASS native nginx", path, actual[0])
        finally:
            proc.terminate()


if __name__ == "__main__":
    try:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            service = f.start(f.C, root, f.initialize())
            try:
                probe(root, service[2], sys.argv[1])
            finally:
                f.stop(service)
    finally:
        if f.created:
            subprocess.run(["docker", "rm", "-f", "-v", f.CONTAINER], check=True)
