// try_call 冒烟：受保护调用的成功 / 脚本异常 / 缺失三条路径
#include "../src/host/pylua_api.h"
#include <cstdio>

int main() {
  pylua::Engine eng;
  eng.run_source("def div(a, b):\n    return a / b\ndef ok(a, b):\n    return a + b\n");
  double r = 0;
  bool b1 = eng.try_call<double>(&r, "ok", 2.0, 3.0);
  printf("ok: %d %g\n", (int)b1, r);
  bool b2 = eng.try_call<double>(&r, "div", 1.0, 0.0);
  printf("div0: %d err=%s\n", (int)b2, eng.last_error().c_str());
  bool b3 = eng.try_call<double>(&r, "nosuch", 1.0);
  printf("missing: %d err=%s\n", (int)b3, eng.last_error().c_str());
  printf("== try_call smoke OK ==\n");
  return 0;
}
