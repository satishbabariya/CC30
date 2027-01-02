cmake_minimum_required(VERSION 3.20)
project(c30 VERSION 0.7.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(C30_STATIC "Put LLVM and, on Linux, the C library into c30c, so that it runs anywhere" OFF)
if(C30_STATIC) # for the libraries that LLVM needs; .tbd: what macOS itself has
  set(CMAKE_FIND_LIBRARY_SUFFIXES .a .tbd)
endif()

find_package(LLVM 18.1 REQUIRED CONFIG)
if(C30_STATIC AND TARGET zstd::libzstd_static AND NOT TARGET zstd::libzstd_shared)
  add_library(zstd::libzstd_shared INTERFACE IMPORTED) # LLVM asks for it by this name
  target_link_libraries(zstd::libzstd_shared INTERFACE zstd::libzstd_static)
endif()
message(STATUS "Using LLVM ${LLVM_PACKAGE_VERSION} from ${LLVM_DIR}")

# Embed the prelude.
set(PRELUDE_CPP ${CMAKE_CURRENT_BINARY_DIR}/Prelude.cpp)
add_custom_command(
  OUTPUT ${PRELUDE_CPP}
  COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/lib/prelude.c30 -DOUT=${PRELUDE_CPP}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Embed.cmake
  DEPENDS lib/prelude.c30 cmake/Embed.cmake)

add_executable(c30c
  src/support/Diag.cpp
  src/syntax/Lexer.cpp
  src/syntax/Parser.cpp
  src/syntax/Format.cpp
  src/legacy/Header.cpp
  src/sema/Type.cpp
  src/sema/Program.cpp
  src/sema/Lower.cpp
  src/sema/LowerExpr.cpp
  src/sema/LowerClosure.cpp
  src/sema/PatternCheck.cpp
  src/sema/Interface.cpp
  src/sema/Interp.cpp
  src/mir/MIR.cpp
  src/analysis/Ownership.cpp
  src/analysis/Borrow.cpp
  src/codegen/CodeGen.cpp
  src/codegen/Debug.cpp
  src/driver/Manifest.cpp
  src/driver/Packages.cpp
  src/driver/Build.cpp
  src/driver/Makefile.cpp
  src/driver/Tools.cpp
  src/driver/Doc.cpp
  src/driver/main.cpp
  ${PRELUDE_CPP})
target_include_directories(c30c PRIVATE src)
target_compile_definitions(c30c PRIVATE C30_VERSION="${PROJECT_VERSION}")
target_include_directories(c30c SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
target_compile_options(c30c PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
if(NOT LLVM_ENABLE_RTTI)
  target_compile_options(c30c PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
endif()
if(LLVM_LINK_LLVM_DYLIB AND NOT C30_STATIC)
  target_link_libraries(c30c PRIVATE LLVM)
else()
  llvm_map_components_to_libnames(LLVM_LIBS core passes instrumentation X86 AArch64 ARM RISCV targetparser)
  target_link_libraries(c30c PRIVATE ${LLVM_LIBS})
endif()
if(C30_STATIC AND NOT APPLE)
  target_link_options(c30c PRIVATE -static)
endif()

enable_testing()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME language COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tests.py $<TARGET_FILE:c30c>)
