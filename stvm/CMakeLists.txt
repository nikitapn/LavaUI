cmake_minimum_required(VERSION 3.20)
project(stvm LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------

find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION} (${LLVM_DIR})")

find_package(BISON 3.5 REQUIRED)
find_package(FLEX 2.6 REQUIRED)

# Distributions differ: some ship per-component static libs, others (Arch,
# Fedora) ship only the monolithic libLLVM.so. Prefer the dylib when present.
if(LLVM_LINK_LLVM_DYLIB OR TARGET LLVM)
  set(LLVM_LIBS LLVM)
  message(STATUS "Linking against the monolithic libLLVM")
else()
  llvm_map_components_to_libnames(LLVM_LIBS
    core support irreader passes analysis transformutils scalaropts instcombine)
  message(STATUS "Linking against LLVM component libraries")
endif()

# ---------------------------------------------------------------------------
# Frontend: flex + bison
# ---------------------------------------------------------------------------

bison_target(STParser
  ${CMAKE_CURRENT_SOURCE_DIR}/grammar/st.y
  ${CMAKE_CURRENT_BINARY_DIR}/st.parser.cpp
  DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/st.parser.hpp
  COMPILE_FLAGS "-Wcounterexamples")

flex_target(STLexer
  ${CMAKE_CURRENT_SOURCE_DIR}/grammar/st.l
  ${CMAKE_CURRENT_BINARY_DIR}/st.lexer.cpp)

add_flex_bison_dependency(STLexer STParser)

# ---------------------------------------------------------------------------
# libstvm -- the VM core. Freestanding C99, shared by the host runner and any
# firmware build. Deliberately has no dependency on LLVM or the compiler.
# ---------------------------------------------------------------------------

add_library(stvm STATIC vm/stvm.c)
target_include_directories(stvm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(stvm PRIVATE -Wall -Wextra)

# ---------------------------------------------------------------------------
# stc -- the compiler
# ---------------------------------------------------------------------------

add_executable(stc
  src/main.cpp
  src/AST.cpp
  src/Driver.cpp
  src/Sema.cpp
  src/IRGen.cpp
  src/RegBytecodeEmitter.cpp
  ${BISON_STParser_OUTPUTS}
  ${FLEX_STLexer_OUTPUTS})

target_include_directories(stc PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_BINARY_DIR}     # generated st.parser.hpp
  ${LLVM_INCLUDE_DIRS})

target_compile_definitions(stc PRIVATE ${LLVM_DEFINITIONS})
# stvm supplies the shared opcode metadata used by the emitter's disassembler.
target_link_libraries(stc PRIVATE ${LLVM_LIBS} stvm)

# LLVM is usually built without RTTI; match it or linking fails.
if(NOT LLVM_ENABLE_RTTI)
  target_compile_options(stc PRIVATE -fno-rtti)
endif()

target_compile_options(stc PRIVATE -Wall -Wextra -Wno-unused-parameter)

# Generated flex/bison sources trip warnings we do not control.
set_source_files_properties(
  ${BISON_STParser_OUTPUTS} ${FLEX_STLexer_OUTPUTS}
  PROPERTIES COMPILE_OPTIONS
    "-Wno-unused-function;-Wno-sign-compare;-Wno-unused-but-set-variable")

# ---------------------------------------------------------------------------
# stvm-run -- host runner
# ---------------------------------------------------------------------------

add_executable(stvm-run vm/main.c)
target_link_libraries(stvm-run PRIVATE stvm)
target_compile_options(stvm-run PRIVATE -Wall -Wextra)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

enable_testing()

# The benchmark doubles as a correctness case: it is the widest program in the
# tree, and every -O level must agree on its result.
file(GLOB ST_TEST_CASES
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/cases/*.st
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/*.st)
foreach(case_file ${ST_TEST_CASES})
  get_filename_component(case_name ${case_file} NAME_WE)
  add_test(NAME st.${case_name}
    COMMAND ${CMAKE_COMMAND}
      -DSTC=$<TARGET_FILE:stc>
      -DSTVM_RUN=$<TARGET_FILE:stvm-run>
      -DCASE=${case_file}
      -DWORKDIR=${CMAKE_CURRENT_BINARY_DIR}/test-out
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/RunCase.cmake)
endforeach()
