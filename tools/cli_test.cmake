# Copyright 2026 Denys Hlushkov
# SPDX-License-Identifier: Apache-2.0

# Runs lsm_cli in both of its modes and compares what it prints.
#   cmake -DCLI=<lsm_cli> -DDIR=<scratch directory> -P cli_test.cmake
file(REMOVE_RECURSE "${DIR}")
file(MAKE_DIRECTORY "${DIR}")

# expect(CODE OUTPUT ARGS...): one command, its exit code and its output.
function(expect code output)
  execute_process(COMMAND "${CLI}" "${DIR}/db" ${ARGN}
                  RESULT_VARIABLE got_code OUTPUT_VARIABLE got ERROR_VARIABLE got_error)
  string(REPLACE "\r\n" "\n" got "${got}")
  if(NOT got_code STREQUAL code OR NOT got STREQUAL output)
    message(SEND_ERROR "lsm_cli ${ARGN}: exit ${got_code}, expected ${code}\n"
                       "printed:  [${got}]${got_error}\nexpected: [${output}]")
  endif()
endfunction()

expect(0 "OK\n" put name "Ada Lovelace")
expect(0 "Ada Lovelace\n" get name)
expect(1 "NotFound\n" get missing)
expect(2 "usage: put KEY VALUE\n" put name)
expect(2 "usage: get KEY\n" get)
expect(2 "unknown command 'frob' (try help)\n" frob)
expect(0 "OK\n" del missing)
expect(0 "name => Ada Lovelace\n(1 keys)\n" scan)
expect(0 "(0 keys)\n" scan a b)
expect(0 "1\n" count)

# Interactive: the value is the rest of the line; without one, put only prints
# how it is used, and "put KEY " stores an empty value.
file(WRITE "${DIR}/input" "put a 1 2  3\nput b\nput c \nput\n\nget a\nget b\nget c\ncompact\ncheck\nscan\nquit\nput d 4\n")
execute_process(COMMAND "${CLI}" "${DIR}/db" INPUT_FILE "${DIR}/input"
                RESULT_VARIABLE code OUTPUT_VARIABLE got)
string(REPLACE "\r\n" "\n" got "${got}")
set(want "OK
usage: put KEY VALUE
OK
usage: put KEY VALUE
1 2  3
NotFound

OK
OK
a => 1 2  3
c => 
name => Ada Lovelace
(3 keys)
")
if(NOT code EQUAL 0 OR NOT got STREQUAL want)
  message(SEND_ERROR "interactive: exit ${code}\nprinted:  [${got}]\nexpected: [${want}]")
endif()
expect(1 "NotFound\n" get d)  # after quit nothing is read
file(REMOVE_RECURSE "${DIR}")
