#!/usr/bin/env python3
"""w10 实验用宿主 TCP 服务：HTTP 固定响应，日志落 build/w10-http.log。"""
import http.server, socketserver, sys

class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"HELLO-FROM-HOST w10\n"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
        with open("build/w10-http.log", "a") as f:
            f.write("%s %s\n" % (self.client_address[0], self.path))
    def log_message(self, *a):
        pass

with socketserver.TCPServer(("127.0.0.1", 8080), H) as httpd:
    httpd.serve_forever()
