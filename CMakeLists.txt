cmake_minimum_required(VERSION 3.20)
project(pylua CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB_RECURSE PYL_SRC CONFIGURE_DEPENDS src/*.cpp)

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

# ---- libmpdec 2.5.1（vendored 剪枝集：MANIFEST.sha256 锁定；decimal 模块底座）----
# CONFIG_64/ASM 与 build.sh 同口径（ASM=x64 gcc 内联汇编；MSVC 不带——本仓 MSVC 存量不兼容）
set(MPD_DIR ${CMAKE_SOURCE_DIR}/third_party/libmpdec)
file(GLOB MPD_SRC ${MPD_DIR}/*.c)
add_library(libmpdec STATIC ${MPD_SRC})
# 🔴 PRIVATE：libmpdec 内部头 io.h 与 CRT <io.h> 同名——目录不得进全局 include 路径
#（消费方 core/decimal* 经相对路径引 mpdecimal.h）
target_include_directories(libmpdec PRIVATE ${MPD_DIR})
target_compile_options(libmpdec PRIVATE -std=c99 -DNDEBUG)
target_compile_definitions(libmpdec PRIVATE CONFIG_64)
if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  target_compile_definitions(libmpdec PRIVATE ASM)
endif()

# Core is exception/RTTI-free by design (see docs/编码规范.md)
#（静态库名 pylua_core：与同名可执行 pylua 冲突——CMake 目标名须唯一）
add_library(pylua_core STATIC ${PYL_SRC})
target_include_directories(pylua_core PUBLIC src)
target_link_libraries(pylua_core PUBLIC yyjson miniz libmpdec)
if(MSVC)
  target_compile_options(pylua_core PRIVATE /utf-8 /GR- /W4)
  target_compile_definitions(pylua_core PUBLIC PYL_NO_COMPUTED_GOTO=1)
else()
  target_compile_options(pylua_core PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(pylua cli/pylua_main.cpp)
add_executable(pyluac cli/pyluac_main.cpp)
add_executable(pyltests tests/test_all.cpp)
foreach(tgt pylua pyluac pyltests)
  target_link_libraries(${tgt} PRIVATE pylua_core)
endforeach()
add_dependencies(pylua pyluac pyltests stdlib_lib)  # 运行前确保 Lib/ 就位

# 嵌入分发双形态（v0.13，build.sh 同产物权威）：静态 libpylua.a + 动态库
add_library(pylua_shared SHARED ${PYL_SRC})
target_include_directories(pylua_shared PUBLIC src)
target_link_libraries(pylua_shared PRIVATE yyjson miniz libmpdec)
set_target_properties(pylua_shared PROPERTIES
  OUTPUT_NAME pylua
  POSITION_INDEPENDENT_CODE ON)
if(MSVC)
  target_compile_options(pylua_shared PRIVATE /utf-8 /GR- /W4)
else()
  target_compile_options(pylua_shared PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
  if(WIN32)
    target_link_libraries(pylua_shared PRIVATE ws2_32)
  endif()
endif()

# 嵌入示例（v0.13 门禁；build.sh 亦编译运行）
foreach(demo embed_demo trycall_demo asyncio_embed_demo asyncio_host_demo apiguard_demo)
  add_executable(${demo} examples/${demo}.cpp)
  target_link_libraries(${demo} PRIVATE pylua_core)
endforeach()

# 二进制扩展库测试插件（loadlib，v0.12）：纯 C MODULE，统一输出 testext.pil
#（build.sh 同产物；suite 272 + tests/ext 门禁共用）
add_library(testext MODULE tests/ext/testext.c)
target_include_directories(testext PRIVATE src)
set_target_properties(testext PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
