# 555_http_srv — 555_http_server 的环回 server（无 .out 辅助模块）
# PyOnLua 走 threads.spawn；CPython 侧由用例用 threading 调 make_server/serve_once。
import http.server
import socketserver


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


def make_server():
    httpd = socketserver.TCPServer(('127.0.0.1', 0), Handler)
    return httpd, httpd.server_address[1]


def serve_once(httpd, count=2):
    for _ in range(count):
        httpd.handle_request()
    httpd.server_close()
    return count


def serve_thread(ch):
    import threads
    httpd, port = make_server()
    threads.send(ch, port)
    n = serve_once(httpd)
    return n
