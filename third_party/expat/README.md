# expat（PyOnLua vendored）

- 来源：`C:\Python\Python-3.15.2-src\Modules\expat`（CPython 3.15.2 内置 expat）
- 用途：`pyexpat.pil` 的 XML 解析底座（`xml.etree.ElementTree` / `xml.dom.minidom`）
- 构建源集：`xcs.c`、`xmlparse.c`、`xmlrole.c`、`xmltok.c`（与 CPython `PCbuild/pyexpat.vcxproj` 一致）
- 编译宏：`-DXML_STATIC`
- 本地修改：`expat_config.h` 不依赖 CPython 的 `pyconfig.h`（BYTEORDER 按编译器字节序宏；其余与 CPython 配置一致）
- 校验：`MANIFEST.sha256`，`build.sh` 构建前执行 `sha256sum -c`
