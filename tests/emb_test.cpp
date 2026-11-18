// emb_test.cpp — 嵌入分阶段最小测试
#include "../src/host/pylua_api.h"
#include <cstdio>
using namespace pylua;

struct V {
  double x, y;
  V(double a, double b) : x(a), y(b) {}
  double len() const { return x + y; }
  void scale(double s) { x *= s; y *= s; }
};

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  Engine eng;
  printf("A: plain run\n");
  eng.run_source("print('hi', 1+2)");
  printf("B: fns first (demo order)\n");
  if (getenv("E1")) eng.def("add", +[](int a, int b) { return a + b; });
  if (getenv("E2")) eng.def_fn("dbl", [](double v) { return v * 2; });
  printf("C: bind class after\n");
  eng.def_class<V>("V").ctor<double, double>().def("len", &V::len)
      .def("scale", &V::scale).def_readonly("x", &V::x);
  printf("D: use class\n");
  eng.run_source("v = V(1, 2)\nprint('made', v.len())");
  printf("ALL OK\n");
  return 0;
}
