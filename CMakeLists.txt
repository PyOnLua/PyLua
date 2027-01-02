cmake_minimum_required(VERSION 3.20)
project(pylua CXX C ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ext/ 内置插件按 C++ 编译：统一启用异常、禁用 RTTI（与内核口径一致）。
# 仅作用于 C++ 编译单元；同 target 内 vendored .c 仍按 C 编译。
function(pyl_ext_cxx target)
  target_compile_options(${target} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fexceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
endfunction()

file(GLOB_RECURSE PYL_SRC CONFIGURE_DEPENDS src/*.cpp)
# src/ext/ 全是外置插件（.pil）源码/适配 TU：单独按 MODULE 编译，不进内核库。
list(FILTER PYL_SRC EXCLUDE REGEX "/src/ext/")
list(FILTER PYL_SRC EXCLUDE REGEX "/src/capi/")
# 可选分配器覆盖适配 TU 不进内核（只在 PYL_USE_MIMALLOC 时编入 mimalloc_override）
list(REMOVE_ITEM PYL_SRC ${CMAKE_SOURCE_DIR}/src/ext/mimalloc_override.cpp)

# ---- v0.15 stdlib 文件库发现位：构建目录 Lib/（可执行经 <exe>/Lib 槽命中，CWD 无关；
# 与 build.sh 同产物语义——脚本标准库源头 = 仓库 stdlib/，缺省不内嵌进二进制）----
add_custom_target(stdlib_lib ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/stdlib ${CMAKE_BINARY_DIR}/Lib
  COMMENT "stdlib -> Lib/")

# ---- yyjson 0.13.0（third_party 两文件直接检入：配置期 SHA256 锁定）----
# 2026-11-21 弃"归档+配置期解压"形态（与 build.sh 同步；tarball 已移除出仓）
set(YY_DIR ${CMAKE_SOURCE_DIR}/third_party/yyjson)
set(YY_SHA_C d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e)
set(YY_SHA_H ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca)
file(SHA256 ${YY_DIR}/yyjson.c YY_GOT_C)
file(SHA256 ${YY_DIR}/yyjson.h YY_GOT_H)
if(NOT YY_GOT_C STREQUAL YY_SHA_C OR NOT YY_GOT_H STREQUAL YY_SHA_H)
  message(FATAL_ERROR "yyjson source checksum mismatch (${YY_DIR})")
endif()
add_library(yyjson STATIC ${YY_DIR}/yyjson.c)
target_include_directories(yyjson PUBLIC ${YY_DIR})
set_target_properties(yyjson PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ---- miniz 3.1.2（third_party 两文件直接检入：配置期 SHA256 锁定）----
# zlib/gzip/zipfile 模块底座 + .plz（zip 归档）import 通道（third_party/miniz/README.md）
set(MZ_C ${CMAKE_SOURCE_DIR}/third_party/miniz/miniz.c)
set(MZ_H ${CMAKE_SOURCE_DIR}/third_party/miniz/miniz.h)
file(SHA256 ${MZ_C} MZ_C_GOT)
file(SHA256 ${MZ_H} MZ_H_GOT)
if(NOT MZ_C_GOT STREQUAL "e2c1aeb66eef9191d8c3feb164db2def2335a61d039bf04ed849f6b042433b30" OR
   NOT MZ_H_GOT STREQUAL "b53b62ed122e559b8f679e3cb787a0b0035fe87a58f909da0e44931678f4e85f")
  message(FATAL_ERROR "miniz source checksum mismatch: third_party/miniz")
endif()
add_library(miniz STATIC ${MZ_C})
target_include_directories(miniz PUBLIC ${CMAKE_SOURCE_DIR}/third_party/miniz)
set_target_properties(miniz PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ---- 可选：mimalloc 3.7.2 全进程分配器覆盖（third_party vendored；默认 OFF）----
# 独立静态库 mimalloc_override：上游单 TU（mi_* 实现）+ 适配 TU（malloc/free/new/delete
# 导出；外来 CRT 指针回落）。链接后模块内分配全走 mimalloc。不并入 pylua_core。
# build.sh 用 MIMALLOC=1 同口径；适配细节见 src/ext/mimalloc_override.cpp 头注。
option(PYL_USE_MIMALLOC "Link vendored mimalloc 3.7.2 as whole-process allocator override" OFF)
if(PYL_USE_MIMALLOC)
  set(MIM_DIR ${CMAKE_SOURCE_DIR}/third_party/mimalloc)
  file(SHA256 ${MIM_DIR}/src/static.c MIM_SHA_C)
  file(SHA256 ${MIM_DIR}/include/mimalloc.h MIM_SHA_H)
  if(NOT MIM_SHA_C STREQUAL "bda0d6d050bb6d47a1f999fb39f7c23fec9797ceef0be6cb507242e36a659446" OR
     NOT MIM_SHA_H STREQUAL "ec00733fcd0d64b8328a173900213f4a26a0e324300c091949cf1e548f42a936")
    message(FATAL_ERROR "mimalloc source checksum mismatch (${MIM_DIR})")
  endif()
  add_library(mimalloc_override STATIC
    ${MIM_DIR}/src/static.c
    ${CMAKE_SOURCE_DIR}/src/ext/mimalloc_override.cpp)
  set_source_files_properties(${MIM_DIR}/src/static.c PROPERTIES LANGUAGE C)
  target_include_directories(mimalloc_override PUBLIC ${MIM_DIR}/include)
  target_compile_definitions(mimalloc_override PUBLIC PYL_USE_MIMALLOC=1)
  target_compile_definitions(mimalloc_override PRIVATE NDEBUG)
  set_target_properties(mimalloc_override PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if(NOT MSVC)
    target_compile_options(mimalloc_override PRIVATE -w)
  endif()
endif()
# 仓内可重编译源码经上游 mimalloc-override.h 宏改写；插件 MODULE 目标不加强制 include。
function(pyl_mimalloc_force_include tgt)
  if(PYL_USE_MIMALLOC)
    target_include_directories(${tgt} PRIVATE
      ${CMAKE_SOURCE_DIR}/third_party/mimalloc/include)
  endif()
  if(PYL_USE_MIMALLOC AND NOT MSVC)
    target_compile_options(${tgt} PRIVATE
      -include ${CMAKE_SOURCE_DIR}/src/ext/mimalloc_force_include.h)
  endif()
endfunction()

# ---- libmpdec 2.5.1（vendored 剪枝集：MANIFEST.sha256 锁定；decimal 模块底座）----
# CONFIG_64/ASM 与 build.sh 同口径（ASM=x64 gcc 内联汇编；MSVC 不带——本仓 MSVC 存量不兼容）
set(MPD_DIR ${CMAKE_SOURCE_DIR}/third_party/libmpdec)
file(GLOB MPD_SRC ${MPD_DIR}/*.c)
add_library(libmpdec STATIC ${MPD_SRC})
# 🔴 PRIVATE：libmpdec 内部头 io.h 与 CRT <io.h> 同名——目录不得进全局 include 路径
#（消费方 core/decimal* 经相对路径引 mpdecimal.h）
target_include_directories(libmpdec PRIVATE ${MPD_DIR})
set_target_properties(libmpdec PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MSVC)
  target_compile_options(libmpdec PRIVATE /DNDEBUG)
else()
  target_compile_options(libmpdec PRIVATE -std=c99 -DNDEBUG)
endif()
target_compile_definitions(libmpdec PRIVATE CONFIG_64)
if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  target_compile_definitions(libmpdec PRIVATE ASM)
endif()

# 内置 C 库与核心同链 mimalloc：yyjson/miniz/libmpdec 有名为 malloc/free/realloc 的
# 结构体成员，不能用标准五个标识符的宏；用 C 适配头保留 _aligned_*/_msize 改写，
# 标准分配符号交给链接期适配 TU（仍走 mimalloc，并保留外来 CRT 指针回落）。
if(PYL_USE_MIMALLOC AND NOT MSVC)
  foreach(tgt yyjson miniz libmpdec)
    target_compile_options(${tgt} PRIVATE
      -I${MIM_DIR}/include
      -include ${CMAKE_SOURCE_DIR}/src/ext/mimalloc_force_include_c.h)
  endforeach()
endif()

# Core is exception/RTTI-free by design (see docs/编码规范.md)
#（静态库名 pylua_core：与同名可执行 pylua 冲突——CMake 目标名须唯一）
add_library(pylua_core STATIC ${PYL_SRC})
pyl_mimalloc_force_include(pylua_core)
target_include_directories(pylua_core PUBLIC src)
target_link_libraries(pylua_core PUBLIC yyjson miniz libmpdec)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(pylua_core PUBLIC Threads::Threads)
endif()
set_target_properties(pylua_core PROPERTIES OUTPUT_NAME pylua)  # 与 build.sh 的 libpylua.a 对齐
if(WIN32)
  # aio.cpp 直接用 WSAStartup/WSAPoll/closesocket，静态库须向所有消费者传播
  target_link_libraries(pylua_core PUBLIC ws2_32)
endif()
if(MSVC)
  target_compile_options(pylua_core PRIVATE /utf-8 /GR- /W4 /EHsc)
  target_compile_definitions(pylua_core PUBLIC PYL_NO_COMPUTED_GOTO=1 PYLUA_CPP_THROW=1)
else()
  target_compile_options(pylua_core PRIVATE -fexceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
  target_compile_definitions(pylua_core PUBLIC PYLUA_CPP_THROW=1)
endif()

# ---- src/mm 子系统库（pylua_mm / mm_smoke）----
# src/mm 已编入 pylua_core（PYL_SRC 递归含 src/*.cpp）；此目标供 tests/mm_smoke
# 单独链接，与主内核共用同一套头文件（value.h 为值层单一来源）。
file(GLOB_RECURSE PYL_MM_SRC CONFIGURE_DEPENDS src/mm/*.cpp src/simd/*.cpp)
add_library(pylua_mm STATIC ${PYL_MM_SRC})
target_include_directories(pylua_mm PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_features(pylua_mm PUBLIC cxx_std_20)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(pylua_mm PUBLIC Threads::Threads)
endif()
if(MSVC)
  target_compile_options(pylua_mm PRIVATE /utf-8 /GR- /W4 /EHsc)
else()
  target_compile_options(pylua_mm PRIVATE -fexceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(mm_smoke tests/mm_smoke.cpp)
target_link_libraries(mm_smoke PRIVATE pylua_mm)
if(MSVC)
  target_compile_options(mm_smoke PRIVATE /utf-8 /GR- /EHsc)
else()
  target_compile_options(mm_smoke PRIVATE -fexceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(pylua cli/pylua_main.cpp)
add_executable(pyluac cli/pyluac_main.cpp)
add_executable(pyltests tests/test_all.cpp)
foreach(tgt pylua pyluac pyltests)
  pyl_mimalloc_force_include(${tgt})
  target_link_libraries(${tgt} PRIVATE pylua_core)
  if(PYL_USE_MIMALLOC)
    target_link_libraries(${tgt} PRIVATE mimalloc_override)
  endif()
endforeach()
add_dependencies(pylua pyluac pyltests stdlib_lib)  # 运行前确保 Lib/ 就位

# 嵌入分发双形态（v0.13，build.sh 同产物权威）：静态 libpylua.a + 动态库
add_library(pylua_shared SHARED ${PYL_SRC})
pyl_mimalloc_force_include(pylua_shared)
target_include_directories(pylua_shared PUBLIC src)
target_link_libraries(pylua_shared PRIVATE yyjson miniz libmpdec)
if(NOT WIN32)
  target_link_libraries(pylua_shared PRIVATE Threads::Threads)
endif()
if(WIN32)
  target_link_libraries(pylua_shared PRIVATE ws2_32)
endif()
if(PYL_USE_MIMALLOC)
  target_link_libraries(pylua_shared PRIVATE mimalloc_override)
endif()
set_target_properties(pylua_shared PROPERTIES
  OUTPUT_NAME pylua
  POSITION_INDEPENDENT_CODE ON)
if(MSVC)
  target_compile_options(pylua_shared PRIVATE /utf-8 /GR- /W4 /EHsc)
  target_compile_definitions(pylua_shared PUBLIC PYLUA_CPP_THROW=1)
else()
  target_compile_options(pylua_shared PRIVATE -fexceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
  target_compile_definitions(pylua_shared PUBLIC PYLUA_CPP_THROW=1)
endif()

# 嵌入示例（v0.13 门禁；build.sh 亦编译运行）
foreach(demo embed_demo stlconv_demo trycall_demo asyncio_embed_demo asyncio_host_demo vmcycle_demo apiguard_demo)
  add_executable(${demo} examples/${demo}.cpp)
  pyl_mimalloc_force_include(${demo})
  target_link_libraries(${demo} PRIVATE pylua_core)
  if(PYL_USE_MIMALLOC)
    target_link_libraries(${demo} PRIVATE mimalloc_override)
  endif()
endforeach()

# 二进制扩展库测试插件（loadlib，v0.12）：纯 C MODULE，统一输出 testext.pil
#（build.sh 同产物；suite 272 + tests/ext 门禁共用）
add_library(testext MODULE tests/ext/testext.c)
target_include_directories(testext PRIVATE src)
set_target_properties(testext PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

# C++ 插件门禁：pylua_ext.hpp 薄封装 + getiter/iternext 槽（build.sh 同产物）
add_library(testcxx MODULE tests/ext/testcxx.cpp)
target_include_directories(testcxx PRIVATE src)
if(MSVC)
  target_compile_options(testcxx PRIVATE /GR- /EHsc)
else()
  target_compile_options(testcxx PRIVATE -fno-exceptions -fno-rtti)
endif()
set_target_properties(testcxx PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

# ABI 版本门禁负例（pyl_abi_version = 999 → loadlib 必须拒绝）
add_library(badlayout MODULE tests/ext/badlayout.c)
target_include_directories(badlayout PRIVATE src)
set_target_properties(badlayout PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

# ---- 同步 socket 原生核插件（2026-12-03 网络标准库轮）：_socket.pil ----
# stdlib/socket.pyl 前端；IPv4/IPv6、TCP/UDP、select 原语，仅依赖系统 socket 库。
add_library(_socket MODULE src/ext/socket/socket_core.cpp)
pyl_ext_cxx(_socket)
target_include_directories(_socket PRIVATE src)
if(WIN32)
  target_link_libraries(_socket PRIVATE ws2_32)
endif()
set_target_properties(_socket PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_socket stdlib_lib)

# ---- Fiber 协作非阻塞 socket 原生核插件（ABI v13）：_fibersocket.pil ----
# stdlib/fibersocket.pyl 前端；原生 Socket 对象提供非阻塞原语、缓冲区零拷贝、容器直通与对象协议钩子。
add_library(_fibersocket MODULE src/ext/fibersocket/fibersocket_core.cpp)
pyl_ext_cxx(_fibersocket)
target_include_directories(_fibersocket PRIVATE src)
if(WIN32)
  target_link_libraries(_fibersocket PRIVATE ws2_32)
endif()
set_target_properties(_fibersocket PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_fibersocket stdlib_lib)

# ---- ctypes 二进制底座插件（2026-11-23 轮）：_ctypes.pil ----
# vendored libffi 3.4.8 剪枝集（与 build.sh 同口径）：Win x64 = ffiw64.c+win64.S；
# POSIX x64 = ffi64.c+unix64.S。dlmalloc.c 不单独编译（closures.c 头文件式消费）。
if(NOT MSVC)
  if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    message(FATAL_ERROR "vendored third_party/libffi only includes x86_64 backend")
  endif()
  set(FFI_DIR ${CMAKE_SOURCE_DIR}/third_party/libffi)
  set(FFI_SRC
    ${FFI_DIR}/src/prep_cif.c
    ${FFI_DIR}/src/types.c
    ${FFI_DIR}/src/closures.c
    ${FFI_DIR}/src/tramp.c)
  if(WIN32)
    list(APPEND FFI_SRC ${FFI_DIR}/src/x86/ffiw64.c ${FFI_DIR}/src/x86/win64.S)
  else()
    list(APPEND FFI_SRC ${FFI_DIR}/src/x86/ffi64.c ${FFI_DIR}/src/x86/unix64.S)
  endif()
  add_library(_ctypes MODULE src/ext/ctypes/ctypes_core.cpp ${FFI_SRC})
  pyl_ext_cxx(_ctypes)
  target_include_directories(_ctypes PRIVATE
    src ${FFI_DIR}/include ${FFI_DIR}/src ${FFI_DIR}/src/x86)
  set_target_properties(_ctypes PROPERTIES PREFIX "" SUFFIX ".pil"
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
  add_dependencies(_ctypes stdlib_lib)
endif()

# ---- complex 原生核插件（2026-12-03）：_complex.pil（stdlib/complex.pyl、cmath.pyl 底座）----
add_library(_complex MODULE src/ext/complex/complex_core.cpp)
pyl_ext_cxx(_complex)
target_include_directories(_complex PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_complex PRIVATE m)
endif()
set_target_properties(_complex PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_complex stdlib_lib)

# ---- csv 原生核插件（2026-12-23 内核瘦身轮）：_csv.pil（stdlib/csv.pyl 底座）----
add_library(_csv MODULE src/ext/csv/csv_core.cpp)
pyl_ext_cxx(_csv)
target_include_directories(_csv PRIVATE src)
set_target_properties(_csv PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_csv stdlib_lib)

# ---- SSL 原生核插件（2026-12-03）：_ssl.pil（运行期动态加载 OpenSSL 3.x）----
add_library(_ssl MODULE src/ext/ssl/ssl_core.cpp)
pyl_ext_cxx(_ssl)
target_include_directories(_ssl PRIVATE src)
if(WIN32)
  target_link_libraries(_ssl PRIVATE ws2_32 crypt32)
else()
  target_link_libraries(_ssl PRIVATE dl)
endif()
set_target_properties(_ssl PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_ssl stdlib_lib)

# ---- SQLite 原生核插件（2026-12-04）：_sqlite3.pil（运行期动态加载系统 SQLite）----
# 不链接 SQLite：Windows 优先 .pil/exe 同目录 sqlite3.dll → winsqlite3.dll；
# POSIX libsqlite3.so.0/.so/.dylib。Windows 构建后把 tools/sqlite3-win/<arch>/
# sqlite3.dll 复制到 Lib/（与 .pil 同目录；该目录不入库）。
add_library(_sqlite3 MODULE src/ext/sqlite3/sqlite_core.cpp)
pyl_ext_cxx(_sqlite3)
target_include_directories(_sqlite3 PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_sqlite3 PRIVATE dl)
endif()
set_target_properties(_sqlite3 PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_sqlite3 stdlib_lib)
if(WIN32)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(SQLITE_ARCH x64)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(SQLITE_ARCH arm64)
  endif()
  if(SQLITE_ARCH AND EXISTS "${CMAKE_SOURCE_DIR}/tools/sqlite3-win/${SQLITE_ARCH}/sqlite3.dll")
    add_custom_command(TARGET _sqlite3 POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/tools/sqlite3-win/${SQLITE_ARCH}/sqlite3.dll"
        "${CMAKE_BINARY_DIR}/Lib/sqlite3.dll"
      COMMENT "sqlite3.dll -> Lib/")
  endif()
endif()

# ---- GNU dbm / ndbm 原生核插件（2027-01-02 dbm 模块轮）：_gdbm.pil / _dbm.pil ----
# 不链接 libgdbm：运行期动态加载系统库（libgdbm / libgdbm_compat / libdb；缺库时
# 模块入口抛 ImportError，dbm.open() 自动跳过）。
add_library(_gdbm MODULE src/ext/dbm/gdbm_core.cpp)
pyl_ext_cxx(_gdbm)
target_include_directories(_gdbm PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_gdbm PRIVATE dl)
endif()
set_target_properties(_gdbm PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_gdbm stdlib_lib)

add_library(_dbm MODULE src/ext/dbm/ndbm_core.cpp)
pyl_ext_cxx(_dbm)
target_include_directories(_dbm PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_dbm PRIVATE dl)
endif()
set_target_properties(_dbm PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_dbm stdlib_lib)

# ---- MariaDB 原生核插件（2026-12-04）：_mariadb.pil（运行期动态加载 MariaDB Connector/C）----
# 不链接 libmariadb：Windows 优先 .pil/exe 同目录 libmariadb.dll；macOS
# libmariadb.3.dylib；POSIX libmariadb.so.3。Windows 构建后把 tools/mariadb-win/<arch>/
# 下的 libmariadb.dll 与认证插件目录 plugin/ 复制到 Lib/（与 .pil 同目录；该目录不入库）。
add_library(_mariadb MODULE
  src/ext/mariadb/mariadb_core.cpp
  src/ext/mariadb/mariadb_conv.cpp
  src/ext/mariadb/mariadb_result.cpp
  src/ext/mariadb/mariadb_stmt.cpp
  src/ext/mariadb/mariadb_conn.cpp)
pyl_ext_cxx(_mariadb)
target_include_directories(_mariadb PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_mariadb PRIVATE dl pthread)
endif()
set_target_properties(_mariadb PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_mariadb stdlib_lib)
if(WIN32)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(MADB_ARCH x64)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(MADB_ARCH arm64)
  endif()
  if(MADB_ARCH AND EXISTS "${CMAKE_SOURCE_DIR}/tools/mariadb-win/${MADB_ARCH}/libmariadb.dll")
    set(MADB_WIN_DIR "${CMAKE_SOURCE_DIR}/tools/mariadb-win/${MADB_ARCH}")
    add_custom_command(TARGET _mariadb POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${MADB_WIN_DIR}/libmariadb.dll" "${CMAKE_BINARY_DIR}/Lib/libmariadb.dll"
      COMMENT "libmariadb.dll -> Lib/")
    if(EXISTS "${MADB_WIN_DIR}/plugin")
      add_custom_command(TARGET _mariadb POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${MADB_WIN_DIR}/plugin" "${CMAKE_BINARY_DIR}/Lib/plugin"
        COMMENT "libmariadb auth plugins -> Lib/plugin")
    endif()
  endif()
endif()

# ---- MySQLdb 原生核插件：_mysqlclient.pil（mysqlclient 2.3.2 兼容驱动）----
# 与 _mariadb 共用 libmariadb.dll 与 plugin/（由上方 _mariadb POST_BUILD 复制）。
add_library(_mysqlclient MODULE
  src/ext/mysqlclient/mysqlclient_core.cpp
  src/ext/mysqlclient/mysqlclient_conn.cpp
  src/ext/mysqlclient/mysqlclient_result.cpp)
pyl_ext_cxx(_mysqlclient)
target_include_directories(_mysqlclient PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_mysqlclient PRIVATE dl pthread)
endif()
set_target_properties(_mysqlclient PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_mysqlclient stdlib_lib)

# ---- PostgreSQL 原生核插件（2026-12-04 psycopg 驱动轮）：_psycopg.pil（运行期动态加载 libpq）----
# 不链接 libpq：Windows 优先 .pil/exe 同目录 libpq.dll；macOS libpq.dylib /
# libpq.5.dylib；POSIX libpq.so.5 / libpq.so。Windows 构建后把 tools/postgresql-win/<arch>/
# 下的 libpq.dll 及其非系统依赖（libintl-8 → libiconv-2）复制到 Lib/（与 .pil 同目录；该目录
# 不入库）。libpq 的 libssl/libcrypto 依赖复用 _ssl 步骤已复制的 tools/openssl-win-3.5（同名
# DLL，不能两份都拷）。手写 ABI 的校验程序见 tests/ext/psycopg_abi_{check,proto}.c。
add_library(_psycopg MODULE
  src/ext/psycopg/psycopg_core.cpp
  src/ext/psycopg/psycopg_conn.cpp
  src/ext/psycopg/psycopg_result.cpp
  src/ext/psycopg/psycopg_cancel.cpp)
pyl_ext_cxx(_psycopg)
target_include_directories(_psycopg PRIVATE src)
if(NOT WIN32)
  target_link_libraries(_psycopg PRIVATE dl)
endif()
set_target_properties(_psycopg PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_psycopg stdlib_lib)
if(WIN32)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(PG_ARCH x64)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(PG_ARCH arm64)
  endif()
  if(PG_ARCH)
    foreach(_pg_dll libpq libintl-8 libiconv-2)
      if(EXISTS "${CMAKE_SOURCE_DIR}/tools/postgresql-win/${PG_ARCH}/${_pg_dll}.dll")
        add_custom_command(TARGET _psycopg POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/tools/postgresql-win/${PG_ARCH}/${_pg_dll}.dll"
            "${CMAKE_BINARY_DIR}/Lib/${_pg_dll}.dll"
          COMMENT "${_pg_dll}.dll -> Lib/")
      endif()
    endforeach()
  endif()
endif()

# ---- expat 原生核插件（2026-12-03）：pyexpat.pil（xml.etree/minidom 底座）----
set(EXPAT_DIR ${CMAKE_SOURCE_DIR}/third_party/expat)
add_library(pyexpat MODULE
  src/ext/expat/expat_core.cpp
  ${EXPAT_DIR}/xcs.c
  ${EXPAT_DIR}/xmlparse.c
  ${EXPAT_DIR}/xmlrole.c
  ${EXPAT_DIR}/xmltok.c)
pyl_ext_cxx(pyexpat)
target_include_directories(pyexpat PRIVATE src ${EXPAT_DIR})
target_compile_definitions(pyexpat PRIVATE XML_STATIC)
set_target_properties(pyexpat PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(pyexpat stdlib_lib)

# hashlib 原生核插件（2026-12-03）：third_party/hashlib 算法 + 插件胶水，
# 输出 build/Lib/_hashlib.pil（stdlib/hashlib.pyl 前端）。
add_library(_hashlib MODULE
  src/ext/hashlib/hashlib_core.cpp
  third_party/hashlib/md5.c
  third_party/hashlib/sha1.c
  third_party/hashlib/sha256.c
  third_party/hashlib/sha512.c)
pyl_ext_cxx(_hashlib)
target_include_directories(_hashlib PRIVATE src third_party/hashlib)
if(NOT WIN32)
  target_link_libraries(_hashlib PRIVATE dl)
endif()
set_target_properties(_hashlib PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_hashlib stdlib_lib)

# aes-gcm-siv 原生核插件（2026-12-03）：third_party/aes-gcm-siv（LINE 1.6.0）
# + 插件胶水，输出 build/Lib/_aes_gcm_siv.pil（stdlib/aes_gcm_siv.pyl 前端）。
# USE_ROM_TABLES 消除运行时生成的可写 AES 表；硬件加速仅在可运行时检测的目标启用。
set(AES_DIR ${CMAKE_SOURCE_DIR}/third_party/aes-gcm-siv)
file(GLOB AES_SRC
  ${AES_DIR}/src/*.c
  ${AES_DIR}/src/generic/*.c
  ${AES_DIR}/src/x86_64/*.c
  ${AES_DIR}/src/arm64/*.c)
add_library(_aes_gcm_siv MODULE
  src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp
  ${AES_SRC})
pyl_ext_cxx(_aes_gcm_siv)
target_include_directories(_aes_gcm_siv PRIVATE
  src
  ${AES_DIR}/include
  ${AES_DIR}/src
  ${AES_DIR}/src/generic
  ${AES_DIR}/src/x86_64
  ${AES_DIR}/src/arm64)
target_compile_definitions(_aes_gcm_siv PRIVATE USE_ROM_TABLES)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND NOT MSVC)
  target_compile_definitions(_aes_gcm_siv PRIVATE USE_INTRINSICS)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)" AND NOT MSVC)
  if(NOT MINGW)  # Windows/ARM64 上游无运行时检测实现，走 generic
    target_compile_definitions(_aes_gcm_siv PRIVATE USE_INTRINSICS USE_NEON)
    target_compile_options(_aes_gcm_siv PRIVATE -march=armv8-a+crypto)
  endif()
endif()
set_target_properties(_aes_gcm_siv PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_aes_gcm_siv stdlib_lib)

# ---- Redis 原生核插件（2026-12-18）：third_party/hiredis 1.5.1 + 插件胶水，
# 输出 build/Lib/_redis.pil（stdlib/redis/ 前端）。async.c 内部 #include dict.c，
# 故不单列 dict.c。----
set(HIREDIS_DIR ${CMAKE_SOURCE_DIR}/third_party/hiredis)
add_library(_redis MODULE
  src/ext/redis/redis_core.cpp
  src/ext/redis/redis_conn.cpp
  src/ext/redis/redis_async.cpp
  src/ext/redis/redis_reply.cpp
  src/ext/redis/redis_tls.cpp
  ${HIREDIS_DIR}/alloc.c
  ${HIREDIS_DIR}/async.c
  ${HIREDIS_DIR}/hiredis.c
  ${HIREDIS_DIR}/net.c
  ${HIREDIS_DIR}/read.c
  ${HIREDIS_DIR}/sds.c
  ${HIREDIS_DIR}/sockcompat.c)
pyl_ext_cxx(_redis)
target_include_directories(_redis PRIVATE src ${HIREDIS_DIR})
if(WIN32)
  target_link_libraries(_redis PRIVATE ws2_32)
else()
  target_link_libraries(_redis PRIVATE pthread)
endif()
set_target_properties(_redis PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_redis stdlib_lib)

# ---- embed-kit 分发包（与 build.sh 同布局）：头件相对布局 + 双库 + stdlib/ ----
set(KIT ${CMAKE_BINARY_DIR}/embed-kit)
file(WRITE ${CMAKE_BINARY_DIR}/embed-kit-README.md
"# PyLua embed-kit\n\n"
"第三方 C++ 宿主嵌入包（CMake 构建）。静态库已链 yyjson/miniz/libmpdec。\n\n"
"## 静态链接\n\n"
"    g++ -std=c++20 my_app.cpp -Iinclude lib/libpylua.a -lws2_32 -static-libgcc -static-libstdc++\n\n"
"（POSIX 去 -lws2_32/-static-*）\n\n"
"## 动态链接（MinGW）\n\n"
"    g++ -std=c++20 my_app.cpp -Iinclude -Llib -lpylua\n\n"
"本包 stdlib/ 为脚本标准库（.pyl）；_ctypes.pil 为 ctypes 二进制底座（外置文件）。\n")
set(KIT_CTYPES_CMD)
if(TARGET _ctypes)
  set(KIT_CTYPES_CMD ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_BINARY_DIR}/Lib/_ctypes.pil ${KIT}/stdlib/)
endif()
set(KIT_IMPLIB_CMD)
if(WIN32)
  set(KIT_IMPLIB_CMD ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_LINKER_FILE:pylua_shared> ${KIT}/lib/)
endif()
add_custom_target(embed_kit ALL
  COMMAND ${CMAKE_COMMAND} -E rm -rf ${KIT}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${KIT}/include/host ${KIT}/lib ${KIT}/stdlib
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/src/pyl.h ${KIT}/include/pyl.h
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/src/host/pylua_api.h ${CMAKE_SOURCE_DIR}/src/host/pylua_ext.h ${KIT}/include/host/
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:pylua_core> ${KIT}/lib/
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:pylua_shared> ${KIT}/lib/
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/stdlib ${KIT}/stdlib
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/embed-kit-README.md ${KIT}/README.md
  ${KIT_CTYPES_CMD}
  ${KIT_IMPLIB_CMD}
  DEPENDS pylua_core pylua_shared
  COMMENT "embed-kit")
if(TARGET _ctypes)
  add_dependencies(embed_kit _ctypes)
endif()
