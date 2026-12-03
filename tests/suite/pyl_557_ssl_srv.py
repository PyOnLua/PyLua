# pyl_557_ssl_srv — 557_ssl 的 TLS echo server（无 .out 辅助模块）
import os
import socket
import ssl

BASE = os.path.join(os.path.dirname(__file__), '..', 'data', 'ssl')
CERT = os.path.join(BASE, 'server.pem')
KEY = os.path.join(BASE, 'server.key')


def make_server():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', 0))
    srv.listen(1)
    return srv, srv.getsockname()[1]


def serve_once(srv):
    conn, addr = srv.accept()
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(CERT, KEY)
    s = ctx.wrap_socket(conn, server_side=True)
    data = s.recv(100)
    s.sendall(b'echo:' + data)
    s.close()
    srv.close()
    return len(data)


def serve_thread(ch):
    import threads
    srv, port = make_server()
    threads.send(ch, port)
    return serve_once(srv)
