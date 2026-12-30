# loadlib_demo — 二进制扩展库最小示例（ABI v13）

三步：

```bash
# 1. 编译插件（零宿主链接——只含公共 ABI 头，须导出 pyl_abi_version() 返回 PYL_ABI_VERSION=13）
clang -shared -fPIC -Isrc examples/loadlib_demo/counter.c -o counter.pil
# gcc 同命令；MSVC：cl /LD /Isrc counter.c /Fe:counter.pil

# 2. 运行脚本（低层原语：显式路径 + 入口名）
./build/pylua examples/loadlib_demo/demo.pyl

# 3. 高层集成：把 counter.pil 放进任一 import 查找根（脚本目录/PYLUAPATH/./lib）
#    之后直接 import counter（入口名约定 pyl_module_<模块名>）
```

完整 ABI 文档见 `docs/插件开发.md`；测试插件全景见 `tests/ext/testext.c`。
