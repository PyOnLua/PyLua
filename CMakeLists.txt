cmake_minimum_required(VERSION 3.20)
project(pylua CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB_RECURSE PYL_SRC CONFIGURE_DEPENDS src/*.cpp)

# ---- yyjson 0.13.0（third_party 归档：配置期 SHA256 校验 + 解压两文件）----
set(YY_TAR ${CMAKE_SOURCE_DIR}/third_party/yyjson/yyjson-0.13.0.tar.gz)
set(YY_SHA 34e0f62a2bc11ab20d601e8ca1cc2b2079503aa45119a19133d89d19b94a0fae)
file(SHA256 ${YY_TAR} YY_GOT)
if(NOT YY_GOT STREQUAL YY_SHA)
  message(FATAL_ERROR "yyjson archive checksum mismatch: ${YY_TAR}")
endif()
set(YY_DIR ${CMAKE_BINARY_DIR}/yyjson/src)
file(MAKE_DIRECTORY ${YY_DIR})
execute_process(COMMAND ${CMAKE_COMMAND} -E tar xzf ${YY_TAR}
  --strip-components=1 yyjson-0.13.0/src/yyjson.c yyjson-0.13.0/src/yyjson.h
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/yyjson RESULT_VARIABLE YY_RC)
if(NOT YY_RC EQUAL 0)
  message(FATAL_ERROR "yyjson extraction failed")
endif()
add_library(yyjson STATIC ${YY_DIR}/yyjson.c)
target_include_directories(yyjson PUBLIC ${YY_DIR})

# Core is exception/RTTI-free by design (see docs/编码规范.md)
add_library(pylua STATIC ${PYL_SRC})
target_include_directories(pylua PUBLIC src)
target_link_libraries(pylua PUBLIC yyjson)
if(MSVC)
  target_compile_options(pylua PRIVATE /utf-8 /GR- /W4)
  target_compile_definitions(pylua PUBLIC PYL_NO_COMPUTED_GOTO=1)
else()
  target_compile_options(pylua PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(pylua cli/pylua_main.cpp)
add_executable(pyluac cli/pyluac_main.cpp)
add_executable(pyltests tests/test_all.cpp)
foreach(tgt pylua pyluac pyltests)
  target_link_libraries(${tgt} PRIVATE pylua)
endforeach()

# 二进制扩展库测试插件（loadlib，v0.12）：纯 C MODULE，统一输出 testext.pil
#（build.sh 同产物；suite 272 + tests/ext 门禁共用）
add_library(testext MODULE tests/ext/testext.c)
target_include_directories(testext PRIVATE src)
set_target_properties(testext PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
