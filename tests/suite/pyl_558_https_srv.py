# pyl_558_https_srv — 558_https 的 TLS HTTP server（无 .out 辅助模块）
import os
import ssl
import socketserver
import http.server

BASE = os.path.join(os.path.dirname(__file__), '..', 'data', 'ssl')
CERT = os.path.join(BASE, 'server.pem')
KEY = os.path.join(BASE, 'server.key')


class Handler(http.server.BaseHTTPRequestHandler):
    def _reply(self):
        n = 0
        if self.command == 'POST':
            n = int(self.headers.get('Content-Length', '0'))
            self.rfile.read(n)
        body = ('%s %s %d' % (self.command, self.path, n)).encode('ascii')
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self._reply()

    def do_POST(self):
        self._reply()

    def log_message(self, *args):
        pass


class TLSServer(socketserver.TCPServer):
    def __init__(self, addr, handler, ctx):
        self.ctx = ctx
        socketserver.TCPServer.__init__(self, addr, handler)

    def get_request(self):
        sock, addr = socketserver.TCPServer.get_request(self)
        return self.ctx.wrap_socket(sock, server_side=True), addr


def make_server():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(CERT, KEY)
    httpd = TLSServer(('127.0.0.1', 0), Handler, ctx)
    return httpd, httpd.server_address[1]


def serve_once(httpd, count=3):
    for _ in range(count):
        httpd.handle_request()
    httpd.server_close()
    return count


def serve_thread(ch):
    import threads
    httpd, port = make_server()
    threads.send(ch, port)
    return serve_once(httpd)
