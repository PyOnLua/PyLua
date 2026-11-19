# libuv v1.53.0（vendored）

- 上游：https://github.com/libuv/libuv （v1.53.0）
- 下载：https://dist.libuv.org/dist/v1.53.0/libuv-v1.53.0.tar.gz（官方发布归档）
- 许可：MIT（见 LICENSE）
- 用途：异步 I/O / 事件循环底座（为后续 async/网络能力预留；当前接入构建并暴露
  `uv` 最小模块 version()/version_int() 证明链接生效；D7 单线程 VM 不变——
  libuv 仅作为宿主可用的能力池）

## 形态：哈希锁定的发布归档（同 yyjson 方式；用户裁定不使用 mimosa 检测本库）

- SHA256：`cb0d6dd2128d5a95bd242c6cc982a24fe608fa93da57b6b4ec763b0018c53e64`
- 完整性依据 = 官方归档 + 构建期校验（三处指纹一致：下载/入仓/build.sh）
- `build.sh` 构建期：校验 → 解压 → gcc 直接编译 `src/*.c` + 平台源
  （win: `src/win/*.c`；unix: `src/unix/*.c`）→ `ar` 归档 `build/libuv.a`
- Windows 链接集：`-lws2_32 -lpsapi -luser32 -liphlpapi -lsynchronization
  -ldbghelp -lole32 -lshell32 -luserenv`

## 升级流程

替换 tarball → 更新本文件与 `build.sh` 的 SHA256 → `bash build.sh` →
`./build/pylua -c "import uv; print(uv.version())"` → 全量门禁。
