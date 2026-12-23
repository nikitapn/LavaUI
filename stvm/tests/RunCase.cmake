# Compiles one .st case and diffs the VM's stdout against the expected output.
#
# The expectation lives in the source file itself, in a trailing comment block:
#
#   (* EXPECT:
#   42
#   TRUE
#   *)
#
# The case is run at every optimisation level, so an optimisation that changes
# observable behaviour fails the test.

foreach(var STC STVM_RUN CASE WORKDIR)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "RunCase.cmake: -D${var} is required")
  endif()
endforeach()

get_filename_component(case_name ${CASE} NAME_WE)
file(MAKE_DIRECTORY ${WORKDIR})

# --- extract the expected output -------------------------------------------
file(READ ${CASE} source)
string(REGEX MATCH "\\(\\* EXPECT:\r?\n(.*)\\*\\)" _match "${source}")
if(NOT _match)
  message(FATAL_ERROR "${case_name}: no (* EXPECT: ... *) block found")
endif()
set(expected "${CMAKE_MATCH_1}")
string(STRIP "${expected}" expected)

# Optional `(* TAGS: PATH=VALUE[:QUALITY] ... *)` block: values a comms stack
# would have published before the scan. Each becomes a --tag argument.
set(tag_args "")
string(REGEX MATCH "\\(\\* TAGS:([^*]*)\\*\\)" _tagmatch "${source}")
if(_tagmatch)
  string(REGEX MATCHALL "[^ \t\r\n]+" _tags "${CMAKE_MATCH_1}")
  foreach(t ${_tags})
    list(APPEND tag_args --tag ${t})
  endforeach()
endif()

# Every -O level must produce identical observable behaviour.
foreach(opt 0 1 2 3)
  set(module ${WORKDIR}/${case_name}.O${opt}.stvm)

  execute_process(
    COMMAND ${STC} -O${opt} ${CASE} -o ${module}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE compile_out
    ERROR_VARIABLE compile_err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR
      "${case_name}: compilation failed at -O${opt} (exit ${rc})\n"
      "${compile_out}${compile_err}")
  endif()

  execute_process(
    COMMAND ${STVM_RUN} --limit 100000000 ${tag_args} ${module}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE run_out
    ERROR_VARIABLE run_err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR
      "${case_name}: VM failed at -O${opt} (exit ${rc})\n${run_err}")
  endif()

  string(STRIP "${run_out}" actual)
  string(REPLACE "\r\n" "\n" actual "${actual}")

  if(NOT actual STREQUAL expected)
    message(FATAL_ERROR
      "${case_name}: output mismatch at -O${opt}\n"
      "--- expected ---\n${expected}\n"
      "--- actual ---\n${actual}\n---")
  endif()
endforeach()

message(STATUS "${case_name}: ok at -O0..-O3")
