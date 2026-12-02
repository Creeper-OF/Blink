import http.server
import subprocess
import threading
import urllib.parse

TESTS_EXE = "/mnt/d/Work/project/Blink_文件管理器/.build/v2/Release/bin/BlinkTests.exe"
STORAGE = {"/hello.txt": b"redirect target body"}


class MiniWebDavHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_PROPFIND(self):
        xml = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<D:multistatus xmlns:D="DAV:">'
            '<D:response><D:href>/dav/</D:href><D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat></D:response>'
            '<D:response><D:href>/dav/' + urllib.parse.quote("测试文档.txt") + '</D:href>'
            '<D:propstat><D:prop><D:getcontentlength>42</D:getcontentlength></D:prop></D:propstat></D:response>'
            '</D:multistatus>'
        ).encode("utf-8")
        self.send_response(207)
        self.send_header("Content-Type", "application/xml; charset=utf-8")
        self.send_header("Content-Length", str(len(xml)))
        self.end_headers()
        self.wfile.write(xml)

    def do_PUT(self):
        length = int(self.headers.get("Content-Length", "0"))
        STORAGE[self.path] = self.rfile.read(length)
        self.send_response(201)
        self.end_headers()

    def do_GET(self):
        if self.path.endswith("/redirect_me"):
            self.send_response(302)
            self.send_header("Location", "/dav/hello.txt")
            self.end_headers()
            return
        body = STORAGE.get("/hello.txt", b"ok")
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_MKCOL(self):
        self.send_response(201)
        self.end_headers()

    def do_DELETE(self):
        STORAGE.pop(self.path, None)
        self.send_response(204)
        self.end_headers()


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MiniWebDavHandler)
port = server.server_address[1]
t = threading.Thread(target=server.serve_forever, daemon=True)
t.start()

try:
    url = f"http://127.0.0.1:{port}/dav"
    proc = subprocess.run([TESTS_EXE, "--webdav-live", url], text=True, capture_output=True)
    print(proc.stdout.strip())
    if proc.stderr:
        print(proc.stderr.strip())
    raise SystemExit(proc.returncode)
finally:
    server.shutdown()
