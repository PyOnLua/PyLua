# pyl_754_https_srv — 754 的 HTTPSServer TLS 环回辅助模块（无 .out）
import os
import http.server

BASE = os.path.join(os.path.dirname(__file__), '..', 'data', 'ssl')
CERT = os.path.join(BASE, 'server.pem')
KEY = os.path.join(BASE, 'server.key')


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b'tls-ok'
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def serve_thread(ch):
    import threads
    srv = http.server.HTTPSServer(('127.0.0.1', 0), Handler,
                                  certfile=CERT, keyfile=KEY)
    threads.send(ch, srv.server_address[1])
    srv.handle_request()
    srv.server_close()
    return 'served'
