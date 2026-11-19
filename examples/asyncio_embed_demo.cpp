// asyncio_embed_demo.cpp — 内嵌 asyncio + 内置 aio 后端演示（v0.9 用户裁定：
// 内嵌调用与独立运行**同用内置 I/O 底座**（Win=IOCP / POSIX=epoll/kqueue/select），
// 宿主无需提供事件源）。对比 asyncio_host_demo.cpp：仅在宿主自有事件模型时才
// 需要 Future 注入契约（token 表 + 逐帧泵）；本例宿主零 I/O 代码——
//
//   eng.call_async<Ret>("main", args...)  ==  asyncio.run(main(args...))
//
// 阻塞驱动至协程 return；事件循环空转点自动 poll 内置 aio。
// 覆盖：timer（sleep）+ 并发 gather + 环回 echo（accept/connect/send/recv）
// + 协程异常经 try_call_async 带回宿主。

#include "../src/host/pylua_api.h"
#include <cstdio>
#include <string>

using namespace pylua;

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  Engine eng;

  const char* MAIN = R"PY(
import asyncio

async def echo_once(lfd, port, msg):
    ct = asyncio.create_task(asyncio.open_connection('127.0.0.1', port))
    afd = await asyncio.sock_accept(lfd)
    cfd = await ct
    await asyncio.sock_sendall(cfd, msg)
    d = await asyncio.sock_recv(afd, 100)              # bytes（v0.10 载荷切换）
    await asyncio.sock_sendall(afd, d.decode().upper().encode())
    r = await asyncio.sock_recv(cfd, 100)
    asyncio.sock_close(afd)
    asyncio.sock_close(cfd)
    return r.decode()

async def main():
    await asyncio.sleep(0.01)                # timer：纯脚本段空转推进（无 I/O 句柄）
    lfd, port = asyncio.start_server(0)      # 环回监听（端口自动分配）
    rs = await asyncio.gather(echo_once(lfd, port, 'one'),
                              echo_once(lfd, port, 'two'),
                              echo_once(lfd, port, 'three'))
    asyncio.sock_close(lfd)
    return '|'.join(rs)

async def boom():
    await asyncio.sleep(0)
    return 1 / 0
)PY";

  if (eng.run_source(MAIN) != 0) return 1;

  // 1) 内嵌异步调用：内置 aio 后端驱动至完成（宿主零 I/O、零泵代码）
  std::string r = eng.call_async<std::string>("main");
  printf("RESULT: %s\n", r.c_str());
  if (r != "ONE|TWO|THREE") {
    fprintf(stderr, "unexpected result: %s\n", r.c_str());
    return 1;
  }

  // 2) 协程异常路径：try_call_async 捕获并带回宿主（不 abort、不打印）
  std::string dummy;
  if (eng.try_call_async<std::string>(&dummy, "boom")) {
    fprintf(stderr, "boom unexpectedly succeeded\n");
    return 1;
  }
  printf("caught: %s\n", eng.last_error().c_str());
  if (eng.last_error().find("ZeroDivisionError") == std::string::npos) {
    fprintf(stderr, "unexpected error: %s\n", eng.last_error().c_str());
    return 1;
  }

  printf("== asyncio embed demo OK ==\n");
  return 0;
}
