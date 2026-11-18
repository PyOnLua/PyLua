cmake_minimum_required(VERSION 3.20)
project(pylua CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB_RECURSE PYL_SRC CONFIGURE_DEPENDS src/*.cpp)

# Core is exception/RTTI-free by design (see docs/编码规范.md)
add_library(pylua STATIC ${PYL_SRC})
target_include_directories(pylua PUBLIC src)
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
