// asyncio_host_demo.cpp — 宿主异步 I/O 注入演示（v0.8.1 契约实证）：
//
//   脚本侧桥：host_fetch() → asyncio.Future（loop.create_future）；
//             token→Future 表；_host_complete(token, value, is_exc) 由宿主回调
//   宿主侧  ：def_fn host_submit（线程池收活，立即返回 token）；
//             工作线程只 push 完成队列（不触 VM）；
//             主线程逐帧：drain 完成队列 → try_call("_host_complete") → call("_pump")
//
// 线程纪律（D7 单线程 VM）：set_result 只在 VM 线程发生（经脚本函数调用）；
// 工作线程与 VM 无接触。GC 安全：Future 由脚本侧 _pending 表与 await 链持有，
// 宿主只传 token（int）。

#include "../src/host/pylua_api.h"
#include <cstdio>
#include <thread>
#include <mutex>
#include <deque>
#include <string>
#include <vector>

using namespace pylua;

struct Completion {
  int token;
  std::string value;
  bool is_exc;
};

static std::mutex g_mtx;
static std::deque<Completion> g_done;
static std::vector<std::thread> g_workers;
static int g_next_token = 1;

static int host_submit(const char* tag, double delay) {
  int tok = g_next_token++;
  std::string t(tag);
  bool as_exc = t == "job-e";  // 特定 tag 走异常注入（is_exc 分支演示）
  g_workers.emplace_back([tok, t, delay, as_exc] {
    std::this_thread::sleep_for(
        std::chrono::duration<double>(delay > 0 ? delay : 0.001));
    std::string val = t + "-done";
    std::lock_guard<std::mutex> lk(g_mtx);
    g_done.push_back({tok, as_exc ? "boom:" + t : val, as_exc});
  });
  return tok;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  Engine eng;

  // 1) native：发起异步操作（宿主线程池收活，立即返回 token）
  eng.def("host_submit", &host_submit);

  // 2) 脚本侧桥 + 泵驱动入口（token 表 / Future 注入 / 单步循环）
  const char* BRIDGE = R"PY(
import asyncio

_pending = {}          # token -> Future（脚本侧持有 → GC 安全）

def host_fetch(tag, delay):
    """发起宿主异步操作，返回 asyncio.Future（await 直接挂起）"""
    fut = asyncio.get_event_loop().create_future()
    tok = host_submit(tag, delay)
    _pending[tok] = fut
    return fut

def _host_complete(tok, value, is_exc):
    """宿主完成回调（仅在 VM 线程被调用）：token -> Future 注入"""
    fut = _pending.pop(tok, None)
    if fut is None:
        return                                  # 已取消/未知 token：容错
    if is_exc:
        fut.set_exception(RuntimeError(str(value)))
    else:
        fut.set_result(value)

_main_task = None
def _start():
    global _main_task
    asyncio.get_event_loop()          # 初始化默认循环后再 create_task（宿主逐帧驱动）
    _main_task = asyncio.create_task(main())
    return True

def _pump():
    """宿主逐帧驱动一步。空转帧（无 ready/无 timer，等宿主注入）返回 False
    ——宿主侧歇片刻再试；回调注入由调用方先行（drain → pump 次序）。
    空转判据须游标感知：len(_ready) 含 _ri 前已消费残留，漏算会把真空转帧
    误送 _run_once——撞上其死锁检测 RuntimeError（宿主注入型事件源合法空转）"""
    if _main_task.done():
        return True
    loop = asyncio.get_event_loop()
    if len(loop._ready) == loop._ri and len(loop._scheduled) == 0:
        return False                          # 在飞 job 尚未完成：等注入
    loop._run_once()
    return _main_task.done()

def _result():
    print('RESULT:', _main_task.result())
    return True
)PY";

  const char* MAIN = R"PY(
async def main():
    # 串行 await
    a = await host_fetch('job-a', 0.05)
    b = await host_fetch('job-b', 0.01)
    # 并发 gather（两个在飞，宿主各注入）
    g = await asyncio.gather(host_fetch('job-c', 0.02),
                             host_fetch('job-d', 0.005))
    # 注入异常路径（宿主对 job-e 以 is_exc 完成异常 → await 点抛出）
    note = 'no-exc'
    try:
        await host_fetch('job-e', 0.01)
    except RuntimeError as e:
        note = 'caught:' + str(e)
    return a + '|' + b + '|' + str(g) + '|' + note
)PY";

  if (eng.run_source(MAIN) != 0) {
    fprintf(stderr, "MAIN run failed: %s\n", eng.last_error().c_str());
    return 1;
  }
  if (eng.run_source(BRIDGE) != 0) {
    fprintf(stderr, "BRIDGE run failed: %s\n", eng.last_error().c_str());
    return 1;
  }
  bool started = false;
  if (!eng.try_call<bool>(&started, "_start") || !started) {
    fprintf(stderr, "_start failed: %s\n", eng.last_error().c_str());
    return 1;
  }

  // 3) 宿主主循环：逐帧 drain 完成 → 注入 → 泵；空转帧歇 1ms（等在飞 job）
  bool done = false;
  while (!done) {
    for (;;) {
      Completion c;
      {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_done.empty()) break;
        c = g_done.front();
        g_done.pop_front();
      }
      eng.call<bool>("_host_complete", c.token, c.value.c_str(), c.is_exc ? 1 : 0);
    }
    bool stepped = eng.call<bool>("_pump");
    if (stepped) {
      done = true;               // pump 返回 True = 主任务完成
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  eng.call<bool>("_result");   // 脚本内 print（_result 尾补 True 以适配 call<bool>）

  for (auto& t : g_workers)
    if (t.joinable()) t.join();
  printf("== asyncio host demo OK ==\n");
  return 0;
}
