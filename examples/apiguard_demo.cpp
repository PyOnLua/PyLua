// apiguard_demo.cpp — 嵌入 API 门禁：实参个数 / self 校验 / 返回值挂根 / __main__ 环境挂根
//（2026-11-26，审核报告致命 33）。build.sh 的示例门禁循环编译运行，末行须含 OK。
// 可带参数只跑一个子项（nargs | self | from | env），缺省全跑。
#include "../src/host/pylua_api.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

struct Vec2 {
  double x, y;
  Vec2(double a = 0, double b = 0) : x(a), y(b) {}
  double length() const { return x * x + y * y; }
};

static int add2(int a, int b) { return a + b; }

static int g_fails = 0;
static void expect(bool ok, const char* what, const std::string& got) {
  if (!ok) {
    g_fails++;
    printf("FAIL %s: got %s\n", what, got.c_str());
  }
}

// ---- ① Thunk 实参个数 / 关键字校验 ----
static void test_nargs() {
  pylua::Engine eng;
  eng.def("add2", &add2);
  eng.def_fn("mul2", [](int a, int b) { return a * b; });
  eng.def_class<Vec2>("Vec2").ctor<double, double>().def("length", &Vec2::length);
  eng.run_source(R"(
def check(fn, *args, **kw):
    try:
        return 'ok ' + str(fn(*args, **kw))
    except TypeError:
        return 'TypeError'
class Other:
    pass
res = []
res.append(check(add2, 1))              # 少一个
res.append(check(add2, 1, 2, 3))        # 多一个
res.append(check(add2, 1, b=2))         # 关键字实参
res.append(check(add2, 1, 2))           # 正好
res.append(check(mul2, 5))              # lambda 桥：少一个
res.append(check(mul2, 5, 6))           # lambda 桥：正好
v = Vec2(3, 4)
res.append(check(v.length, 1))          # 成员函数：多一个
res.append(check(Vec2.__init__, v, 1.0))     # 构造：少一个
def getres():
    return res
)");
  std::vector<std::string> res = eng.call<std::vector<std::string>>("getres");
  const char* want[] = {"TypeError", "TypeError", "TypeError", "ok 3", "TypeError", "ok 30",
                        "TypeError", "TypeError"};
  expect(res.size() == 8, "nargs count", std::to_string(res.size()));
  for (size_t i = 0; i < res.size() && i < 8; i++) {
    std::string w = want[i];
    expect(res[i] == w, "nargs case", std::to_string(i) + " want " + w + " got " + res[i]);
  }
  printf("[apiguard] nargs: done\n");
}

// ---- ② self_ptr / 构造器的 self 校验 ----
static void test_self() {
  pylua::Engine eng;
  eng.def_class<Vec2>("Vec2").ctor<double, double>().def("length", &Vec2::length);
  eng.run_source(R"(
def check(fn, *args):
    try:
        return 'ok ' + str(fn(*args))
    except TypeError:
        return 'TypeError'
class Other:
    pass
res = []
v = Vec2(3, 4)
res.append(check(v.length))
res.append(check(Vec2.length, 42))           # 非实例：整数
res.append(check(Vec2.length, 'abc'))        # 非实例：字符串
res.append(check(Vec2.length, Other()))      # 另一个（未绑定）类的实例
res.append(check(Vec2.__init__, 42))         # 构造器：self 不是实例
res.append(check(Vec2.length, [1, 2]))       # 非实例：列表
old = v.__ptr
v.__ptr = 'bad'
res.append(check(v.length))                  # __ptr 不是整数
v.__ptr = old
res.append(check(v.length))                  # 复原
def getres():
    return res
)");
  std::vector<std::string> res = eng.call<std::vector<std::string>>("getres");
  const char* want[] = {"ok 25.0", "TypeError", "TypeError", "TypeError", "TypeError", "TypeError",
                        "TypeError", "ok 25.0"};
  expect(res.size() == 8, "self count", std::to_string(res.size()));
  for (size_t i = 0; i < res.size() && i < 8; i++) {
    std::string w = want[i];
    expect(res[i] == w, "self case", std::to_string(i) + " want " + w + " got " + res[i]);
  }
  printf("[apiguard] self: done\n");
}

// ---- ③ 纯宿主层 Conv::from：返回值在转换期间（__str__ 重入 + 整程回收）保持挂根 ----
static void test_from() {
  pylua::Engine eng;
  eng.run_source(R"(
import gc
class Noisy:
    def __str__(self):
        gc.collect()          # 转换期间整程回收：被转换的容器不得被收走
        for i in range(2000):
            str(i) + 'x'      # 再造一批幼年垃圾，搅动堆
        return 'n'
def make_list():
    return ['a', 'bb', 'ccc'] + [Noisy() for i in range(60)]
def make_map():
    d = {}
    for i in range(40):
        d['k' + str(i) + 'x'] = Noisy()
    return d
def getone():
    return Noisy()
)");
  std::vector<std::string> vs = eng.call<std::vector<std::string>>("make_list");
  expect(vs.size() == 63, "from vector size", std::to_string(vs.size()));
  expect(vs.size() == 63 && vs[0] == "a" && vs[2] == "ccc" && vs[3] == "n",
         "from vector content", vs.size() == 63 ? vs[0] + "," + vs[3] : "-");
  std::map<std::string, std::string> ms = eng.call<std::map<std::string, std::string>>("make_map");
  expect(ms.size() == 40, "from map size", std::to_string(ms.size()));
  expect(ms.count("k7x") == 1 && ms["k7x"] == "n", "from map content", "-");
  std::string one = eng.call<std::string>("getone");
  expect(one == "n", "from scalar", one);
  printf("[apiguard] from: done\n");
}

// ---- ④ __main__ 环境：纯宿主层整程回收后仍可用 ----
static void test_env() {
  pylua::Engine eng;
  eng.run_source("import gc\ndef getmark():\n    return marker\nmarker = 7\n");
  // 纯宿主层整程回收：此刻没有任何 __main__ 函数被调用或钉住，它的 globals 只能靠登记成模块活下来
  //（gc.collect() 在本实现返回 None——按 Value 取，不经 Conv）
  eng.call_of<pyl::Value>("gc", "collect");
  eng.run_source("marker2 = marker + 1\n");               // 写已释放的字典（修复前）
  expect(eng.call<long long>("getmark") == 7, "env call after collect", "-");
  expect(eng.global("marker2") != pyl::VAL_NONE, "env global after collect", "-");
  expect(eng.global_of("__main__", "marker") != pyl::VAL_NONE, "env __main__ module", "-");
  printf("[apiguard] env: done\n");
}

// ---- ⑤ 异常 __str__ 再抛：exc_text ↔ guarded_from 不得互递归栈溢出 ----
static void test_exc_str() {
  pylua::Engine eng;
  eng.run_source(R"(
class BadExc(Exception):
    def __str__(self):
        raise BadExc()
def boom():
    raise BadExc()
)");
  int out = 0;
  bool ok = eng.try_call<int>(&out, "boom");
  expect(!ok, "exc_str try_call fails", ok ? "true" : "false");
  expect(eng.last_error().find("<exception in str()>") != std::string::npos,
         "exc_str fallback msg", eng.last_error());
  printf("[apiguard] exc_str: done\n");
}

int main(int argc, char** argv) {
  const char* only = argc > 1 ? argv[1] : nullptr;
  if (!only || strcmp(only, "nargs") == 0) test_nargs();
  if (!only || strcmp(only, "self") == 0) test_self();
  if (!only || strcmp(only, "from") == 0) test_from();
  if (!only || strcmp(only, "env") == 0) test_env();
  if (!only || strcmp(only, "exc_str") == 0) test_exc_str();
  if (g_fails == 0) {
    printf("== apiguard smoke OK ==\n");
    return 0;
  }
  printf("== apiguard FAILED: %d ==\n", g_fails);
  return 1;
}
