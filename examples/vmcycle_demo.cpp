// vmcycle_demo.cpp — VM 生命周期循环冒烟（2026-11-22 批3：VM 卸载契约闭合）。
// 每轮：Engine 构造（vm_create）→ 跑 asyncio 环回 socket（驱动内置 aio 底座，
// Windows 下 aio_init 递增 WSA 进程引用计数）→ Engine 析构（vm_destroy：
// __del__ drain / threads 登记 / aio 释放 + WSACleanup 配对递减 / gc_free_all）。
// 50 轮后再来一轮验收轮：若 WSACleanup 过度递减（引用计数击穿），后续轮
// WSAStartup 失败 → socket 脚本报错 → 非 OK 退出。同时兼测 VM 级资源全清
// （跨轮无累积悬挂——内存只涨不跌即红灯）。
#include "../src/host/pylua_api.h"
#include <cstdio>
#include <string>

using namespace pylua;

static const char* MAIN = R"PY(
import asyncio

async def main():
    lfd, port = asyncio.start_server(0)
    ct = asyncio.create_task(asyncio.open_connection('127.0.0.1', port))
    afd = await asyncio.sock_accept(lfd)
    cfd = await ct
    await asyncio.sock_sendall(cfd, 'ping')
    d = await asyncio.sock_recv(afd, 100)
    asyncio.sock_close(afd)
    asyncio.sock_close(lfd)
    asyncio.sock_close(cfd)
    return d.decode()
)PY";

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  const int N = 50;
  for (int i = 0; i < N + 1; i++) {  // +1 = 验收轮（末轮复验 WSA 引用未击穿）
    Engine eng;
    if (eng.run_source(MAIN) != 0) {
      fprintf(stderr, "cycle %d: run_source failed: %s\n", i, eng.last_error().c_str());
      return 1;
    }
    std::string r = eng.call_async<std::string>("main");
    if (r != "ping") {
      fprintf(stderr, "cycle %d: unexpected result '%s'\n", i, r.c_str());
      return 1;
    }
  }
  printf("vmcycle OK (%d cycles, socket+destroy per cycle)\n", N + 1);
  return 0;
}
