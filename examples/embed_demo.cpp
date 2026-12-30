// embed_demo.cpp — C++ 宿主嵌入演示（技术方案 §10 / P3 验收）：
// 注册函数与类 → 跑脚本 → 回读全局 → 反向调用脚本函数。

#include "../src/host/pylua_api.h"
#include <cstdio>
#include <cmath>

using namespace pylua;

struct Vec2 {
  double x, y;
  Vec2(double px, double py) : x(px), y(py) {}
  double length() const { return std::sqrt(x * x + y * y); }
  double dot(const Vec2& other) const { return x * other.x + y * other.y; }  // 值参数（句柄不直接支持，演示标量路径）
  void scale(double s) {
    x *= s;
    y *= s;
  }
};

static int add_impl(int a, int b) { return a + b; }

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  Engine eng;

  // 全局函数（函数指针 / lambda）
  eng.def("add", &add_impl);
  double factor = 10.0;
  eng.def_fn("scale10", [factor](double v) { return v * factor; });

  // 类绑定
  eng.def_class<Vec2>("Vec2")
      .ctor<double, double>()
      .def("length", &Vec2::length)
      .def("scale", &Vec2::scale)
      .def_readonly("x", &Vec2::x);

  // 脚本：用绑定的 API
  const char* SRC =
      "v = Vec2(3, 4)\n"
      "print('len(3,4) =', v.length())\n"
      "v.scale(2)\n"
      "print('scaled len =', v.length(), 'x =', v.x)\n"
      "print('add(2,3) =', add(2, 3))\n"
      "print('scale10(1.5) =', scale10(1.5))\n"
      "def magnitude(vx, vy):\n"
      "    return (vx * vx + vy * vy) ** 0.5\n"
      "def make_dict(k):\n"
      "    return {'n': k, 'tag': 'embed'}\n"
      "result = 'embed-ok'\n";
  int rc = eng.run_source(SRC);
  if (rc != 0) return rc;

  // 宿主读取脚本全局
  Value g = eng.global("result");
  printf("global result = %s\n", pyl_strvalue(eng.raw(), g)->data);

  // 宿主回调脚本函数
  double m = eng.call<double>("magnitude", 5.0, 12.0);
  printf("callback magnitude(5,12) = %g\n", m);

  // call<Value> 透传 + hold 持久根：脚本返回 dict → 宿主持住 → 强制 GC 后取回完好
  Value d = eng.call<Value>("make_dict", 7);
  int64_t h = eng.hold(d);
  eng.run_source("import gc; gc.collect()");  // 全量回收——无 hold 时 d 悬空
  Value back = eng.held(h);
  ::pyl::Root<Dict> rd(eng.raw(), (Dict*)v_ptr(back));
  ::pyl::Root<Str> rk(eng.raw(), pyl_str_c(eng.raw(), "n"));
  Value n;
  dict_get(eng.raw(), rd, rk.value(), &n);
  int64_t nv = 0;
  v_as_int64(eng.raw(), n, &nv);
  printf("held dict n = %lld\n", (long long)nv);
  printf("release = %d\n", (int)eng.release(h));
  printf("held after release = %d\n", eng.held(h) == VAL_NONE);
  printf("== embed demo OK ==\n");
  return 0;
}
