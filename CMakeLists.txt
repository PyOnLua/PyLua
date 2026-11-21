cmake_minimum_required(VERSION 3.20)
project(pylua CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB_RECURSE PYL_SRC CONFIGURE_DEPENDS src/*.cpp)

# ---- yyjson 0.13.0（third_party 归档：配置期 SHA256 校验 + 解压两文件）----
# 注：CMake ≥4.0 的 `cmake -E tar` 不认 --strip-components（docs/已知问题.md），
# 故整包 ARCHIVE_EXTRACT 后取子目录路径（3.18+ 内建，不经外部命令）
set(YY_TAR ${CMAKE_SOURCE_DIR}/third_party/yyjson/yyjson-0.13.0.tar.gz)
set(YY_SHA 34e0f62a2bc11ab20d601e8ca1cc2b2079503aa45119a19133d89d19b94a0fae)
file(SHA256 ${YY_TAR} YY_GOT)
if(NOT YY_GOT STREQUAL YY_SHA)
  message(FATAL_ERROR "yyjson archive checksum mismatch: ${YY_TAR}")
endif()
set(YY_DIR ${CMAKE_BINARY_DIR}/yyjson/yyjson-0.13.0/src)
file(ARCHIVE_EXTRACT INPUT ${YY_TAR} DESTINATION ${CMAKE_BINARY_DIR}/yyjson)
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

# Core is exception/RTTI-free by design (see docs/编码规范.md)
#（静态库名 pylua_core：与同名可执行 pylua 冲突——CMake 目标名须唯一）
add_library(pylua_core STATIC ${PYL_SRC})
target_include_directories(pylua_core PUBLIC src)
target_link_libraries(pylua_core PUBLIC yyjson miniz)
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

# 嵌入分发双形态（v0.13，build.sh 同产物权威）：静态 libpylua.a + 动态库
add_library(pylua_shared SHARED ${PYL_SRC})
target_include_directories(pylua_shared PUBLIC src)
target_link_libraries(pylua_shared PRIVATE yyjson miniz)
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
foreach(demo embed_demo trycall_demo asyncio_embed_demo asyncio_host_demo)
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
