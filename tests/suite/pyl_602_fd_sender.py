# pyl_602_fd_sender — 602_asyncio_fd_readers 的外部发送方（无 .out 辅助模块；threads.spawn 起，
# .py 后缀不入套件扫描）。延迟 delay 秒后连接 127.0.0.1:port 并发送 payload。
import socket
import time


def connect_after(port, delay, payload):
    time.sleep(delay)
    s = socket.socket()
    s.connect(('127.0.0.1', port))
    s.sendall(payload.encode('ascii'))
    time.sleep(0.05)
    s.close()
