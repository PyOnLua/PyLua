// stlconv_demo.cpp — Conv STL 容器族演示：
// 四族双向（vector↔list / map+unordered_map↔dict / optional↔T|None / pair+tuple↔tuple）
// + 任意嵌套递归 + gc.set_threshold(1) 低阈值强收下的大结构转换端到端正确性
// + 多容器/string 混合实参（Engine 即转即 pin 契约）+ 严格口径（vector 只收
// list、tuple 只收 tuple——TypeError 可被脚本 try/except 捕获）。

#include "../src/host/pylua_api.h"
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace pylua;

static int fails = 0;
#define CHECK(cond, msg)                                            \
  do {                                                              \
    if (cond) printf("%-42s OK\n", msg);                            \
    else { printf("%-42s FAIL\n", msg); fails++; }                  \
  } while (0)

// 宿主函数收容器实参（Thunk from 方向）；值形参与 const 引用形参两种形态
static std::vector<int> odds_of(std::vector<int> v) {
  std::vector<int> out;
  for (int x : v)
    if (x % 2) out.push_back(x);
  return out;
}
static std::map<std::string, int> wordcount(const std::vector<std::string>& ws) {
  std::map<std::string, int> out;
  for (const std::string& w : ws) out[w]++;
  return out;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  Engine eng;

  eng.def("odds", &odds_of);                                        // 函数指针 + 值形参
  eng.def_fn("wc", [](const std::vector<std::string>& ws) {         // const& 形参走 Conv<const T&> 剥壳
    return wordcount(ws);
  });

  const char* SRC =
      "def total(xs):\n"
      "    return sum(xs)\n"
      "def nested_sum(m):\n"
      "    t = 0\n"
      "    for k in m:\n"
      "        for x in m[k]:\n"
      "            if x is not None:\n"
      "                t += x\n"
      "    return t\n"
      "def label(p):\n"
      "    if p is None:\n"
      "        return 'none'\n"
      "    return 'some:' + str(p)\n"
      "def pair_sum(t):\n"
      "    return t[0] + t[1]\n"
      "def pair_up(a, b):\n"
      "    return (b, a)\n"
      "def evens(n):\n"
      "    return [i * 2 for i in range(n)]\n"
      "def conf():\n"
      "    return {'alpha': 1, 'beta': 2}\n"
      "def sparse():\n"
      "    return {'a': 1, 'b': None, 'c': 3}\n"
      "def maybe(x):\n"
      "    return None if x < 0 else x * 10\n"
      "def mix(a, b, c, d):\n"
      "    return a[0] + b['k'] + len(c) + d[1][1]\n"
      "def len_total(ws):\n"
      "    t = 0\n"
      "    for w in ws:\n"
      "        t += len(w)\n"
      "    return t\n"
      "def odd_total(xs):\n"
      "    return sum(odds(xs))\n"
      "def wc_of(ws):\n"
      "    return wc(ws)['pylua']\n"
      "def strict_probe():\n"
      "    try:\n"
      "        return odds((1, 2, 3))\n"
      "    except TypeError:\n"
      "        return 'caught'\n";
  int rc = eng.run_source(SRC);
  if (rc != 0) return rc;

  // ---- to 方向：宿主 → 脚本 ----
  CHECK(eng.call<int>("total", std::vector<int>{1, 2, 3, 4, 5}) == 15,
        "vector<int> -> list");
  std::map<std::string, std::vector<std::optional<int>>> nested = {
      {"a", {1, std::nullopt, 3}}, {"b", {10, 20}}};
  CHECK(eng.call<int>("nested_sum", nested) == 34,
        "map<str, vector<optional<int>>> -> dict");
  CHECK(eng.call<std::string>("label", std::optional<int>(7)) == "some:7",
        "optional -> T");
  CHECK(eng.call<std::string>("label", std::optional<int>()) == "none",
        "nullopt -> None");
  CHECK(eng.call<int>("pair_sum", std::pair<int, int>{3, 9}) == 12,
        "pair -> tuple");
  CHECK(eng.call<int>("pair_sum", std::tuple<int, int>{2, 8}) == 10,
        "tuple -> tuple");

  // ---- from 方向：脚本 → 宿主 ----
  std::vector<int> ev = eng.call<std::vector<int>>("evens", 4);
  CHECK(ev == (std::vector<int>{0, 2, 4, 6}), "list -> vector<int>");
  std::map<std::string, int> cm = eng.call<std::map<std::string, int>>("conf");
  CHECK(cm.size() == 2 && cm.at("beta") == 2, "dict -> map<str, int>");
  std::unordered_map<std::string, int> um =
      eng.call<std::unordered_map<std::string, int>>("conf");
  CHECK(um.size() == 2 && um.at("alpha") == 1, "dict -> unordered_map<str, int>");
  std::optional<int> o1 = eng.call<std::optional<int>>("maybe", 5);
  std::optional<int> o2 = eng.call<std::optional<int>>("maybe", -1);
  CHECK(o1.has_value() && *o1 == 50 && !o2.has_value(), "T|None -> optional");
  auto sm = eng.call<std::map<std::string, std::optional<int>>>("sparse");
  CHECK(sm.at("a").has_value() && !sm.at("b").has_value() && sm.at("c") == 3,
        "dict -> map<str, optional<int>>");
  auto pr = eng.call<std::pair<int, std::string>>("pair_up", "L", 7);
  CHECK(pr.first == 7 && pr.second == "L", "tuple -> pair<int, str>");
  auto tp = eng.call<std::tuple<int, std::string>>("pair_up", "L", 7);
  CHECK(std::get<0>(tp) == 7 && std::get<1>(tp) == "L", "tuple -> tuple<int, str>");

  // ---- 宿主函数收发容器（Thunk 通道）----
  CHECK(eng.call<int>("odd_total", std::vector<int>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}) == 25,
        "def: vector arg in, vector out");
  CHECK(eng.call<int>("wc_of", std::vector<std::string>{"pylua", "c", "pylua"}) == 2,
        "def_fn: const vector<str>& arg, map out");

  // ---- 严格口径：tuple 实参给 vector 形参 = TypeError（脚本可捕获）----
  CHECK(eng.call<std::string>("strict_probe") == "caught",
        "strict: tuple arg -> TypeError caught");

  // ---- try_call 负向：Ret 转换失败同走 false + last_error（保护帧内，不 abort）----
  std::vector<int> sink_v;
  CHECK(!eng.try_call(&sink_v, "conf") &&
            eng.last_error().find("TypeError") != std::string::npos,
        "try_call: dict ret -> vector = false+TypeError");
  std::tuple<int, int> sink_t;
  CHECK(!eng.try_call(&sink_t, "evens", 4) &&
            eng.last_error().find("TypeError") != std::string::npos,
        "try_call: list ret -> tuple = false+TypeError");

  // ---- GC 压力：低阈值强收 + 多实参混合（即转即 pin 加固）----
  eng.run_source("import gc; gc.set_threshold(1)");  // 幼年阈值 1%：近乎逐分配回收
  std::vector<int> a{40};
  std::map<std::string, int> b{{"k", 2}};
  std::string c = "xyz";
  std::vector<std::vector<int>> d{{0}, {0, 5}};
  CHECK(eng.call<int>("mix", a, b, c, d) == 50,
        "4 mixed args under set_threshold(1)");

  std::vector<int> big(50000);
  for (int i = 0; i < 50000; i++) big[i] = i;
  CHECK(eng.call<int64_t>("total", big) == 49999LL * 50000 / 2,
        "50k to-direction under forced GC");
  // 字符串重载：填装期每元素一次 gc_alloc（pyl_str_new），脚本执行期高频回收
  // ——转换链路（含 pin 槽位）端到端完整性的最重压力形态
  std::vector<std::string> words(20000);
  int64_t expw = 0;
  for (int i = 0; i < 20000; i++) {
    words[i] = "w" + std::to_string(i);
    expw += (int64_t)words[i].size();
  }
  CHECK(eng.call<int64_t>("len_total", words) == expw,
        "20k strings fill-window under forced GC");
  std::vector<int> big2 = eng.call<std::vector<int>>("evens", 20000);
  CHECK(big2.size() == 20000 && big2[19999] == 39998,
        "20k from-direction under forced GC");

  if (fails) {
    printf("== stlconv demo FAIL (%d) ==\n", fails);
    return 1;
  }
  printf("== stlconv demo OK ==\n");
  return 0;
}
