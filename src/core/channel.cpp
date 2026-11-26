// channel.cpp — threads 模块底座（v0.10）：Lua 式单线程多 universe 并发。
// 模型：threads.spawn 在新 OS 线程内 vm_create 独立 VM（堆/模块/GC/事件循环全隔
// 离，D7 纪律不变——VM 内部零锁零原子）；线程间只经 Channel 消息传递（拷贝语义：
// serialize 编码字节，GC 不可见 → 零 GC 协调；不共享任何堆对象）。
// 本文件是进程级 native 层：mutex/condvar 的合法域。注册表 cid/tid → 实体；
// pyl 侧 T_CHANNEL/T_THREAD 仅持 id 句柄（GC 回收减引用；native 调用参数在协程
// 栈上为 GC 根 ⇒ send/recv/join 阻塞期间实体必然存活，无需额外守护引用）。
// 跨线程唤醒：发送方/线程完成时 pyl_aio_wake(等待方的唤醒句柄)。等待方经 __th_watch
// 登记：**先 pyl_aio_warm 再置 wait_wake**（保证唤醒通道就绪先于任何可能的发送；
// 注册表锁提供跨线程 happens-before）。登记的是句柄而不是 VM*：句柄在目标 VM 销毁后
// 仍然有效（warm 过的状态永久保留），抄走副本后解锁再唤醒不再与 vm_destroy 竞态
// （2026-11-26，审核报告致命 13）。锁纪律：持锁期间禁止 pyl_error/分配
// （longjmp 穿越锁 = 死锁）——错误与对象构造一律出锁后进行。

#include "../pyl.h"
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <cstring>
#include <cstdlib>

namespace pyl {

namespace {

#define TARG(i) (vm.co->stack[ab + (i)])
#define TNARG(n) do { if (nargs < (n)) pyl_error(vm, EXC_TYPE, "missing argument"); } while (0)

// ---------------- 实体 ----------------
struct ChanImpl {
  std::deque<std::string> q;   // serialize 编码消息
  size_t cap = 0;              // 0 = 无界
  bool closed = false;
  int refs = 0;                // 存活 T_CHANNEL 句柄数（跨 VM 计数；0 → 删除）
  void* wait_wake = nullptr;     // arecv 登记的等待方唤醒句柄（单读者约束，v0.10；不随 VM 释放）
  // 写端生命周期绑定（Rust-mpsc 型，防写端死亡挂死读者）：spawn 绑定 +1 / 线程
  // 结束 -1；曾绑定且 writers==0 → 排空存量后 recv/arecv 得 Closed（EOF）
  int writers = 0;
  bool ever_bound = false;
};

struct ThreadImpl {
  std::thread th;
  bool done = false;
  bool ok = false;             // true: 文本=结果编码；false: 文本=异常文本
  bool daemon = false;
  bool seized = false;         // shutdown 已接管（完成路径不再触碰；实体不释放）
  bool started = false;        // B6：父线程已完成 ti->th 赋值（g_m 下置位）——此前
                               // 完成路径不得触碰 th/自清（与赋值构成数据竞争）
  // 结果编码 / 异常文本（2026-11-25：std::string → malloc 缓冲）。构建禁 C++ 异常
  //（-fno-exceptions）：std::string 分配失败只能 terminate；malloc 失败可判，降级为
  // 固定文案。buf 非 null＝malloc 块（'\0' 结尾，析构释放）；否则 text 指向静态字面量
  char* buf = nullptr;
  const char* text = "";
  size_t len = 0;
  ~ThreadImpl() { free(buf); }  // notneedpin
  int refs = 0;
  void* wait_wake = nullptr;     // ajoin 登记方的唤醒句柄
};

// 进程级注册表（全部操作持 g_m）
std::mutex g_m;
std::condition_variable g_chan_cv;    // channel 收发唤醒（send/recv/close 通知）
std::condition_variable g_thread_cv;  // join 等待（线程完成通知）
std::map<int, ChanImpl*> g_chans;
std::map<int, ThreadImpl*> g_threads;
int g_next_id = 1;

ChanImpl* chan_find(int cid) {  // notneedpin
  auto it = g_chans.find(cid);
  return it == g_chans.end() ? nullptr : it->second;
}
ThreadImpl* thread_find(int tid) {  // notneedpin
  auto it = g_threads.find(tid);
  return it == g_threads.end() ? nullptr : it->second;
}

// ---------------- 句柄构造（先分配对象、后取引用）----------------
// 2026-11-26，审核报告高危 14 (d)：原先先 refs++ 再 gc_alloc——分配抛错（OOM）时这一份引用
// 永远还不回去，实体随句柄数的错误而永不清退（线程完成也不释放）。改为先建句柄对象（可抛，
// 此刻还没欠任何引用）、再在锁内取引用。cid/tid 先清 0：实体已不在时对象成垃圾，回收钩子按
// 0 号查不到实体、不动引用计数（id 从 1 起发）
Value mk_chan_handle(VM& vm, int cid) {
  Channel* ch = (Channel*)gc_alloc(vm, T_CHANNEL, sizeof(Channel));
  ch->cid = 0;
  { std::lock_guard<std::mutex> g(g_m);
    ChanImpl* c = chan_find(cid);
    if (!c) return VAL_NONE;
    c->refs++;
    ch->cid = (int32_t)cid; }
  return v_ptrv(ch);
}
// reserved：调用方已在锁内为这个句柄预留了引用（n_spawn——子线程的完成路径与句柄构造竞争）
Value mk_thread_handle(VM& vm, int tid, bool reserved) {
  ThreadH* th = (ThreadH*)gc_alloc(vm, T_THREAD, sizeof(ThreadH));
  th->tid = 0;
  { std::lock_guard<std::mutex> g(g_m);
    ThreadImpl* t = thread_find(tid);
    if (!t) return VAL_NONE;
    if (!reserved) t->refs++;
    th->tid = (int32_t)tid; }
  return v_ptrv(th);
}

// ---------------- 线程体（独立 universe）----------------
// 子 VM 内执行 threads.__th_main(mod, qual, args_ser, cids)：
//   import mod → getattr qual → f(*(channels + args)) → serialize.dumps(结果)
// 异常降级为文本（跨 VM 异常降级为文本，v0.10 边界）。
//
// 🔴 2026-11-25 OOM 安全（原实现三个洞，硬 OOM 下都不是"报错"而是崩）：
//   ① pyl_pcall 之前的模块装载/实参构造/gc_pin 是一串可抛分配，没有落点——抛错即
//      longjmp 到子 VM 尚未安装的 recover；
//   ② 错误转文本的 pyl_strvalue 内部直接 pyl_call（异常类 __str__ 是脚本，需分配），
//      硬 OOM 下再抛同样无处可落；
//   ③ 文本是 std::string——构建禁 C++ 异常，拷贝分配失败即 std::terminate。
// 现全段子 VM 操作跑在 pyl_pcall_native 的落点下；OOM 单例直接取字面量、不调 __str__
//（同宿主 Engine::guarded_from 的处理）；文本落 malloc 缓冲，失败降级为固定文案
struct WorkerCtx {
  const std::string* mod;
  const std::string* qual;
  const std::string* args_ser;
  const std::vector<int>* cids;
  const std::string* script_dir;
  Value exc;           // worker_str：待转文本的异常值
  Str* text;           // 产物文本（子 VM 内；vm_destroy 前有效）
  const char* fixed;   // 非 null＝以固定文案失败（不进子 VM 转文本）
  bool ok;             // true＝text 是结果编码
};

// 引导子 VM + 调 __th_main。任何抛错（分配失败/脚本异常）上抛到 pyl_pcall_native 落点
static void worker_run(VM& vm, void* ud) {
  WorkerCtx& c = *(WorkerCtx*)ud;
  if (!c.script_dir->empty())
    pyl_set_script_dir(vm, c.script_dir->c_str());  // v0.12：走统一入口（反射子 VM sys.path[0]）
  pyl_run_threads_module(vm);  // 懒加载（bootstrap 不含 threads，v0.10）
  Value th_main = VAL_NONE;
  Value mv;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "threads"), &mv) &&
      v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)
    dict_get_str(vm, ((Module*)v_ptr(mv))->globals, pyl_str_c(vm, "__th_main"), &th_main);
  if (!(v_is_ptr(th_main) && v_ptr(th_main)->tt == T_FUNCTION)) {
    c.fixed = "threads module unavailable in child VM";
    return;
  }
  List* cl = pyl_new_list(vm);
  Value argv[4] = {
      v_ptrv(pyl_str_raw(vm, c.mod->data(), (uint32_t)c.mod->size())),
      v_ptrv(pyl_str_raw(vm, c.qual->data(), (uint32_t)c.qual->size())),
      v_ptrv(pyl_str_raw(vm, c.args_ser->data(), (uint32_t)c.args_ser->size())),
      v_ptrv(cl)};
  for (int cid : *c.cids) list_push(vm, cl, pyl_int(vm, cid));
  // 传不钉（2026-11-25）：argv 只作为实参传出（pyl_call 入口先压栈成根）——无需 pin
  Value out = pyl_call(vm, th_main, argv, 4);  // 异常直接上抛（落点在外层 thread_body）
  // L3：out 仅存 C 局部——strvalue 对非 str 返回值会跑 __str__（重入可触发 GC）
  PinGuard pout(vm, out);
  c.text = pyl_strvalue(vm, out);
  c.ok = true;
}

// 异常转文本：str(异常实例)。__str__ 可再抛，由外层落点接住
static void worker_str(VM& vm, void* ud) {
  WorkerCtx& c = *(WorkerCtx*)ud;
  PinGuard p(vm, c.exc);
  c.text = pyl_strvalue(vm, c.exc);
}

static void thread_body(std::string mod, std::string qual, std::string args_ser,
                        std::vector<int> cids, std::string script_dir,
                        ThreadImpl* ti) {
  WorkerCtx c{&mod, &qual, &args_ser, &cids, &script_dir, VAL_NONE, nullptr, nullptr, false};
  // 文本落缓冲。🔴 须在 vm_destroy 之前调：c.text 指向子 VM 内的 Str
  auto store_text = [&]() {
    if (c.fixed) {
      ti->text = c.fixed;
      ti->len = strlen(c.fixed);
      ti->ok = false;
      return;
    }
    size_t n = c.text ? c.text->len : 0;
    ti->buf = (char*)malloc(n + 1);
    if (ti->buf) {
      if (n) memcpy(ti->buf, c.text->data, n);
      ti->buf[n] = 0;
      ti->text = ti->buf;
      ti->len = n;
      ti->ok = c.ok;
    } else {  // 连文本都拷不出来：按失败报（原实现在这里 std::terminate）
      ti->text = "out of memory";
      ti->len = 13;
      ti->ok = false;
    }
  };
  VM* vm = vm_create();
  if (!vm) {
    c.fixed = "vm_create failed";
    store_text();
  } else {
    Value exc = VAL_NONE;
    if (pyl_pcall_native(*vm, worker_run, &c, &exc) != 0) {
      // 子 VM 内抛错。预置 OOM 单例走字面量：str() 要执行异常类 __str__（脚本，需
      // 分配），硬 OOM 下再抛即无 recover 可落；其它异常在落点保护下转文本
      if (v_is_ptr(vm->mem_err) && exc == vm->mem_err) {
        c.fixed = "out of memory";
      } else {
        c.exc = exc;
        if (pyl_pcall_native(*vm, worker_str, &c, &exc) != 0)
          c.fixed = (v_is_ptr(vm->mem_err) && exc == vm->mem_err)
                        ? "out of memory" : "<exception: str() failed>";
      }
    }
    store_text();
    vm_destroy(vm);
  }
  // 完成：登记结果 → 解绑写端（排空后 EOF 语义）→ 唤醒等待方 → 句柄已弃则自清
  std::vector<void*> wakes;        // 唤醒句柄（pyl_aio_warm 返回）；出锁后逐个唤醒
  wakes.reserve(cids.size() + 1);  // 锁外预留：锁内 push_back 不再分配
  //（2026-11-26，审核报告高危 14 (c)：原先是定长 8 项，线程绑定的 channel 多于 7 个时，
  // 第 9 个及以后的等待者收不到唤醒——在 poll(-1) 上永远挂着）
  {
    std::lock_guard<std::mutex> g(g_m);
    if (!ti->seized) {
      // 文本字段（text/len/ok/buf）已在锁外写好；此处持锁置 done 即发布（父线程
      // 持同一把锁读 done 后再取字段，happens-before 成立）
      ti->done = true;
      if (ti->wait_wake) wakes.push_back(ti->wait_wake);
      ti->wait_wake = nullptr;
      // 写端生命周期解绑：曾绑定且归零 → 排空存量后读者得 EOF；唤醒挂起的 arecv；
      // 同步归还 n_spawn 为在途 cid 预留的 c->refs（High-13：防父线程 GC 先释放 ChanImpl）
      for (int cid : cids) {
        if (ChanImpl* c = chan_find(cid)) {
          if (c->writers > 0) c->writers--;
          if (c->writers == 0 && c->ever_bound && c->q.empty() && c->wait_wake)
            wakes.push_back(c->wait_wake);
          if (c->writers == 0 && c->ever_bound && c->q.empty())
            c->wait_wake = nullptr;
          if (--c->refs <= 0) {
            g_chans.erase(cid);
            delete c;
          }
        }
      }
      if (ti->started && --ti->refs <= 0) {
        // --refs 释放自持引用。started 现在恒为 true（n_spawn 在同一把锁内构造线程并置位），
        // 守卫原样保留；句柄亦全弃（句柄那一份引用在 n_spawn 锁内预留）：本路径独占清理权
        //（出锁后不再触碰 ti）
        int tid = 0;
        for (auto& kv : g_threads)
          if (kv.second == ti) { tid = kv.first; break; }
        if (tid) g_threads.erase(tid);
        if (ti->th.joinable()) ti->th.detach();
        delete ti;
        ti = nullptr;
      }
    }
  }
  g_thread_cv.notify_all();
  g_chan_cv.notify_all();  // 同步 recv 等待者（EOF 可取）
  for (void* wk : wakes) pyl_aio_wake(wk);
}

// ---------------- natives（__th_ 前缀；threads 模块注入）----------------
static Value n_channel(VM& vm, uint32_t ab, int nargs, Dict*) {
  int64_t cap = 0;
  if (nargs >= 1 && !v_as_int64(vm, TARG(0), &cap))
    pyl_error(vm, EXC_TYPE, "channel cap must be int");
  int cid;
  { std::lock_guard<std::mutex> g(g_m);
    cid = g_next_id++;
    ChanImpl* c = new ChanImpl();
    c->cap = (size_t)(cap > 0 ? cap : 0);
    g_chans[cid] = c; }
  return mk_chan_handle(vm, cid);
}

static Value n_wrap(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  int64_t cid;
  if (!v_as_int64(vm, TARG(0), &cid)) pyl_error(vm, EXC_TYPE, "wrap expects int cid");
  Value h = mk_chan_handle(vm, (int)cid);
  if (h == VAL_NONE) pyl_error(vm, EXC_VALUE, "unknown channel id");
  return h;
}

// send(ch, payload_str, timeout_ms)：True=入队；False=已关闭；超时 → RuntimeError
static Value n_send(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(2);
  Value chv = TARG(0);
  if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
    pyl_error(vm, EXC_TYPE, "send expects a channel");
  Str* s = pyl_strvalue(vm, TARG(1));
  if (!s) pyl_error(vm, EXC_TYPE, "send payload must be str");
  int64_t tms = -1;
  if (nargs >= 3 && !v_as_int64(vm, TARG(2), &tms))
    pyl_error(vm, EXC_TYPE, "timeout must be int");
  std::string payload(s->data, s->len);
  int cid = ((Channel*)v_ptr(chv))->cid;
  int rc;  // 0 ok / 1 closed / 2 timeout
  void* wake = nullptr;
  {
    std::unique_lock<std::mutex> lk(g_m);
    ChanImpl* cc = chan_find(cid);
    if (!cc || cc->closed) rc = 1;
    else {
      auto deadline =
          tms < 0 ? std::chrono::steady_clock::time_point::max()
                  : std::chrono::steady_clock::now() + std::chrono::milliseconds(tms);
      while (cc->cap && cc->q.size() >= cc->cap) {
        if (cc->closed) break;
        if (tms < 0) g_chan_cv.wait(lk);
        else {
          auto now = std::chrono::steady_clock::now();
          if (now >= deadline) break;
          g_chan_cv.wait_until(lk, deadline);
        }
        // B7：等待可跨 pyl_threads_shutdown 清场（closed 置位 + 摘链 delete）——
        // 每次唤醒后重查，落空即按 closed 退出（不再触碰已释放实体）
        if (!(cc = chan_find(cid))) break;
      }
      if (!cc || cc->closed) rc = 1;
      else if (cc->cap && cc->q.size() >= cc->cap) rc = 2;
      else {
        cc->q.push_back(std::move(payload));
        if (cc->wait_wake) { wake = cc->wait_wake; cc->wait_wake = nullptr; }
        rc = 0;
      }
    }
  }
  if (rc == 0) {
    g_chan_cv.notify_all();  // 唤醒（有界）发送方与接收方
    if (wake) pyl_aio_wake(wake);
    return VAL_TRUE;
  }
  if (rc == 2) {
    std::string().swap(payload);  // 释放超时丢弃的大消息缓冲再 longjmp（High-16）
    pyl_error(vm, EXC_RUNTIME, "send timeout");
  }
  return VAL_FALSE;
}

// recv(ch, timeout_ms)：str=消息；None=关闭且空（EOF）；False=超时
static Value n_recv(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value chv = TARG(0);
  if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
    pyl_error(vm, EXC_TYPE, "recv expects a channel");
  int64_t tms = -1;
  if (nargs >= 2 && !v_as_int64(vm, TARG(1), &tms))
    pyl_error(vm, EXC_TYPE, "timeout must be int");
  int cid = ((Channel*)v_ptr(chv))->cid;
  int rc;  // 0 got / 1 eof / 2 timeout
  std::string payload;
  {
    std::unique_lock<std::mutex> lk(g_m);
    ChanImpl* c = chan_find(cid);
    if (!c) rc = 1;
    else {
      auto deadline =
          tms < 0 ? std::chrono::steady_clock::time_point::max()
                  : std::chrono::steady_clock::now() + std::chrono::milliseconds(tms);
      while (c->q.empty() && !c->closed &&
             !(c->ever_bound && c->writers == 0)) {
        if (tms < 0) g_chan_cv.wait(lk);
        else {
          auto now = std::chrono::steady_clock::now();
          if (now >= deadline) break;
          g_chan_cv.wait_until(lk, deadline);
        }
        if (!(c = chan_find(cid))) break;  // B7：跨 shutdown 清场重查（同 n_send）
      }
      if (c && !c->q.empty()) { payload = std::move(c->q.front()); c->q.pop_front(); rc = 0; }
      else if (!c || c->closed || (c->ever_bound && c->writers == 0)) rc = 1;
      else rc = 2;
    }
  }
  if (rc == 0) {
    g_chan_cv.notify_all();  // 有界发送方腾位
    return v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false));
  }
  if (rc == 1) return VAL_NONE;
  return VAL_FALSE;
}

// 关闭：send 拒绝；recv 排空存量后 EOF；唤醒全部等待者
static Value n_close(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value chv = TARG(0);
  if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
    pyl_error(vm, EXC_TYPE, "close expects a channel");
  int cid = ((Channel*)v_ptr(chv))->cid;
  void* wake = nullptr;
  { std::lock_guard<std::mutex> g(g_m);
    if (ChanImpl* c = chan_find(cid)) {
      c->closed = true;
      if (c->wait_wake) { wake = c->wait_wake; c->wait_wake = nullptr; }
    } }
  g_chan_cv.notify_all();
  if (wake) pyl_aio_wake(wake);
  return VAL_NONE;
}

// spawn(mod, qual, args_ser, channels_list, daemon) → T_THREAD
static Value n_spawn(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(5);
  Str *mod = nullptr, *qual = nullptr, *args_ser = nullptr;
  if (v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_STR) mod = (Str*)v_ptr(TARG(0));
  if (v_is_ptr(TARG(1)) && v_ptr(TARG(1))->tt == T_STR) qual = (Str*)v_ptr(TARG(1));
  if (v_is_ptr(TARG(2)) && v_ptr(TARG(2))->tt == T_STR) args_ser = (Str*)v_ptr(TARG(2));
  if (!mod || !qual || !args_ser)
    pyl_error(vm, EXC_TYPE, "spawn expects (str, str, str, list, bool)");
  Value chl = TARG(3);
  if (!(v_is_ptr(chl) && v_ptr(chl)->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "spawn channels must be a list");
  List* chs = (List*)v_ptr(chl);
  std::vector<int> cids;
  for (uint32_t i = 0; i < chs->size; i++) {
    Value v = chs->items[i];
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_CHANNEL))
      pyl_error(vm, EXC_TYPE, "spawn channels must contain channels");
    cids.push_back(((Channel*)v_ptr(v))->cid);
  }
  bool daemon = TARG(4) == VAL_TRUE;
  const char* sd = vm.script_dir ? vm.script_dir : "";
  // 前置分配 ThreadH（High-13）：避免启线程后再分配 OOM 导致 ThreadImpl 永久泄漏
  ThreadH* th = (ThreadH*)gc_alloc(vm, T_THREAD, sizeof(ThreadH));
  th->tid = 0;
  ThreadImpl* ti = nullptr;  // R12：规范 §8 创建即 nullptr
  int tid;
  { std::lock_guard<std::mutex> g(g_m);
    tid = g_next_id++;
    ti = new ThreadImpl();
    ti->daemon = daemon;
    g_threads[tid] = ti;
    // 写端生命周期绑定 + 在途 cid 引用预留（High-13：防父线程 GC 先释放 ChanImpl）
    for (int cid : cids)
      if (ChanImpl* c = chan_find(cid)) { c->refs++; c->writers++; c->ever_bound = true; }
    ti->th = std::thread(thread_body, std::string(mod->data, mod->len),
                         std::string(qual->data, qual->len),
                         std::string(args_ser->data, args_ser->len),
                         std::move(cids), std::string(sd), ti);
    ti->started = true;
    // 引用计数 = 2：线程自持 1 + 交付给 th 的句柄 1
    ti->refs = 2;
  }
  th->tid = tid;
  return v_ptrv(th);
}

// join(t, timeout_ms) → 是否已结束（阻塞等待）
static Value n_join(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value tv = TARG(0);
  if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
    pyl_error(vm, EXC_TYPE, "join expects a thread");
  int64_t tms = -1;
  if (nargs >= 2 && !v_as_int64(vm, TARG(1), &tms))
    pyl_error(vm, EXC_TYPE, "timeout must be int");
  int tid = ((ThreadH*)v_ptr(tv))->tid;
  bool done;
  {
    std::unique_lock<std::mutex> lk(g_m);
    ThreadImpl* t = thread_find(tid);
    if (!t) return VAL_TRUE;  // 实体已清（结束且句柄弃）——语义上已结束
    // 无超时走 wait（2026-11-26，审核报告高危 14 (b)）：原先恒以 time_point::max() 调
    // wait_until，语义上等价但把"永远"交给库实现去算
    if (tms < 0) {
      while (!t->done) g_thread_cv.wait(lk);
    } else {
      auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(tms);
      while (!t->done) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        g_thread_cv.wait_until(lk, deadline);
      }
    }
    done = t->done;
  }
  return done ? VAL_TRUE : VAL_FALSE;
}

static Value n_alive(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value tv = TARG(0);
  if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
    pyl_error(vm, EXC_TYPE, "alive expects a thread");
  int tid = ((ThreadH*)v_ptr(tv))->tid;
  std::lock_guard<std::mutex> g(g_m);
  ThreadImpl* t = thread_find(tid);
  return (t && !t->done) ? VAL_TRUE : VAL_FALSE;
}

// result(t) → None(未结束) | (True, 结果编码 str) | (False, 异常文本 str)
static Value n_result(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value tv = TARG(0);
  if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
    pyl_error(vm, EXC_TYPE, "result expects a thread");
  int tid = ((ThreadH*)v_ptr(tv))->tid;
  bool ok; std::string payload;
  { std::lock_guard<std::mutex> g(g_m);
    ThreadImpl* t = thread_find(tid);
    if (!t || !t->done) return VAL_NONE;
    ok = t->ok;
    payload.assign(t->text, t->len); }  // 锁内拷出（出锁后才可做 VM 分配）
  Value items[2] = {ok ? VAL_TRUE : VAL_FALSE,
                    v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false))};
  Tuple* tp = pyl_new_tuple(vm, items, 2);
  return v_ptrv(tp);
}

// watch(obj)（arecv/ajoin 登记入口；单参数兼容 Channel/Thread）：
//   就绪 → 直接取走（Channel: str|False(EOF)；Thread: (ok,payload)）
//   未就绪 → 登记 wait_wake 并返回 None（发送方/完成方 wake 本 VM → 事件循环 drain 再来取）
static Value n_watch(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value obj = TARG(0);
  if (!(v_is_ptr(obj) && (v_ptr(obj)->tt == T_CHANNEL || v_ptr(obj)->tt == T_THREAD)))
    pyl_error(vm, EXC_TYPE, "watch expects a channel or thread");
  void* wake = pyl_aio_warm(vm);  // 先备唤醒通道，再登记（防唤醒丢失，见文件头）
  if (v_ptr(obj)->tt == T_CHANNEL) {
    int cid = ((Channel*)v_ptr(obj))->cid;
    int rc;  // 0 payload / 1 eof / 3 registered
    std::string payload;
    { std::lock_guard<std::mutex> g(g_m);
      ChanImpl* c = chan_find(cid);
      if (!c) rc = 1;
      else if (!c->q.empty()) {
        payload = std::move(c->q.front());
        c->q.pop_front();
        c->wait_wake = nullptr;
        rc = 0;
      } else if (c->closed || (c->ever_bound && c->writers == 0)) rc = 1;
      else { c->wait_wake = wake; rc = 3; } }
    if (rc == 0) {
      g_chan_cv.notify_all();
      return v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false));
    }
    if (rc == 1) return VAL_FALSE;
    return VAL_NONE;
  }
  int tid = ((ThreadH*)v_ptr(obj))->tid;
  bool ok = false, have = false;
  std::string payload;
  { std::lock_guard<std::mutex> g(g_m);
    ThreadImpl* t = thread_find(tid);
    if (t && t->done) { ok = t->ok; payload.assign(t->text, t->len); have = true; }
    else if (t) t->wait_wake = wake; }
  if (!have) return VAL_NONE;
  Value items[2] = {ok ? VAL_TRUE : VAL_FALSE,
                    v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false))};
  Tuple* tp = pyl_new_tuple(vm, items, 2);
  return v_ptrv(tp);
}

// __th_call(f, list)：以列表元素为实参调用 f（子线程目标函数调用展开——避开
// 编译期星号调用，见 prelude THREADS_SRC 注释）
static Value n_call(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(2);
  Value f = TARG(0), lv = TARG(1);
  if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "__th_call expects (fn, list)");
  List* l = (List*)v_ptr(lv);
  return pyl_call(vm, f, l->items, l->size);
}

// __th_mod_classes(m) → {类名: 类}（v0.11 实例跨 VM：worker 模块级类自动收集——
// serialize loads 的 classes 表来源；脚本层无模块 __dict__，故 native 提供）
static Value n_mod_classes(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value mv = TARG(0);
  if (!(v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE))
    pyl_error(vm, EXC_TYPE, "__th_mod_classes expects module");
  Module* m = (Module*)v_ptr(mv);
  Rooted<Dict*> out(vm, pyl_new_dict(vm));  // 构造窗：dict_set 实例键重入
  if (m->globals) {
    for (uint32_t i = 0; i < m->globals->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
      Entry& e = m->globals->entries[i];
      if (e.k == VAL_UNDEF || e.v == VAL_UNDEF) continue;
      if (v_is_ptr(e.v) && v_ptr(e.v)->tt == T_TYPE)
        dict_set(vm, out, e.k, e.v);
    }
  }
  return v_ptrv(out);
}

// __th_wrap_list(cids) → [Channel 句柄...]（__th_main 的接线展开 native 化——
// 同上，压缩 bootstrap 末模块编译足迹）
static Value n_wrap_list(VM& vm, uint32_t ab, int nargs, Dict*) {
  TNARG(1);
  Value lv = TARG(0);
  if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "__th_wrap_list expects a list");
  List* src = (List*)v_ptr(lv);
  Rooted<List*> out(vm, pyl_new_list(vm));
  for (uint32_t i = 0; i < src->size; i++) {  // nokeep: 每轮建出的句柄随即 list_push 进结果，个数等于列表长度
    int64_t cid;
    if (!v_as_int64(vm, src->items[i], &cid))
      pyl_error(vm, EXC_TYPE, "__th_wrap_list expects ints");
    list_push(vm, out, mk_chan_handle(vm, (int)cid));
  }
  return v_ptrv(out);
}

}  // namespace

// ---------------- pyl.h 导出（生命周期）----------------
int pyl_channel_create(int cap) {
  std::lock_guard<std::mutex> g(g_m);
  int cid = g_next_id++;
  ChanImpl* c = new ChanImpl();
  c->cap = (size_t)(cap > 0 ? cap : 0);
  g_chans[cid] = c;
  return cid;
}

void pyl_channel_unref(int cid) {
  std::lock_guard<std::mutex> g(g_m);
  ChanImpl* c = chan_find(cid);
  if (!c) return;
  if (--c->refs <= 0) {
    g_chans.erase(cid);
    delete c;
  }
}

void pyl_thread_unref(int tid) {
  std::lock_guard<std::mutex> g(g_m);
  ThreadImpl* t = thread_find(tid);
  if (!t) return;
  if (--t->refs <= 0) {
    if (t->done) {  // 完成路径不会再触碰（done 置位于同一锁内）——安全清理
      g_threads.erase(tid);
      if (t->th.joinable()) t->th.detach();
      delete t;
    }
    // 未 done：由完成路径自清（refs==0 分支）
  }
}

void pyl_threads_note_vm_destroy(VM& vm) {
  void* h = pyl_aio_wake_handle(vm);  // 未 warm 过的 VM 不可能有登记
  if (!h) return;
  std::lock_guard<std::mutex> g(g_m);
  for (auto& kv : g_chans)
    if (kv.second->wait_wake == h) kv.second->wait_wake = nullptr;
  for (auto& kv : g_threads)
    if (kv.second->wait_wake == h) kv.second->wait_wake = nullptr;
}

void pyl_threads_shutdown(bool join_all) {
  std::vector<ThreadImpl*> ts;
  std::vector<ChanImpl*> cs;
  { std::lock_guard<std::mutex> g(g_m);
    // B7：done 置位解阻塞中的 join 等待者；chan 置 closed——阻塞收发被唤醒后
    // 重查落空即按 closed 语义退出（原先不通知：等待者要么永等要么醒后读已
    // 释放实体）
    for (auto& kv : g_threads) {
      kv.second->seized = true;
      kv.second->done = true;
      ts.push_back(kv.second);
    }
    g_threads.clear();
    for (auto& kv : g_chans) { kv.second->closed = true; cs.push_back(kv.second); }
    g_chans.clear(); }
  g_chan_cv.notify_all();
  g_thread_cv.notify_all();
  for (ThreadImpl* t : ts) {
    if (t->th.joinable()) {
      if (join_all && !t->daemon) t->th.join();
      else t->th.detach();
    }
    // ThreadImpl 不释放：daemon 完成路径可能仍在读（seized 已挡住状态写，但指针
    // 本身需存活至线程退出）——shutdown 后一次性泄漏（进程退出场景，量级=线程数）
  }
  for (ChanImpl* c : cs) delete c;  // 线程已 join/detach，无阻塞中的收发方触碰
}

// natives 注入 threads 模块（模块由 prelude THREADS_SRC 建立；PYLUA_NO_PRELUDE 时跳过）
void rt_register_threads(VM& vm) {  // notneedpin
  Value mv;
  if (!dict_get_str(vm, vm.modules, pyl_str_c(vm, "threads"), &mv) ||
      !v_is_ptr(mv) || v_ptr(mv)->tt != T_MODULE)
    return;
  Module* m = (Module*)v_ptr(mv);
  static const struct { const char* name; NativeFn fn; } FNS[] = {
      {"__th_channel", n_channel}, {"__th_wrap", n_wrap},
      {"__th_send", n_send},       {"__th_recv", n_recv},
      {"__th_close", n_close},     {"__th_spawn", n_spawn},
      {"__th_join", n_join},       {"__th_alive", n_alive},
      {"__th_result", n_result},   {"__th_watch", n_watch},
      {"__th_call", n_call},       {"__th_wrap_list", n_wrap_list},
      {"__th_mod_classes", n_mod_classes},  // v0.11 实例跨 VM：模块级类收集
  };
  for (auto& e : FNS) {
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;  // 先清（2026-11-24 R11）：gc_alloc 不清零，半建对象被回收扫到时
                        // 不读垃圾字段（methods.cpp reg_method 同型）
    n->name = pyl_str_c(vm, e.name);
    n->fn = e.fn;
    n->user = nullptr;
    dict_set_str(vm, m->globals, n->name, v_ptrv(n));
  }
}

}  // namespace pyl



