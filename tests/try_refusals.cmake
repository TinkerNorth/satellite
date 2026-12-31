# SPDX-License-Identifier: LGPL-3.0-or-later
# Runs PROGRAM, test_hermetic_refusals, once for each thing no test may do. Each run has to end as a
# failure that names it.
execute_process(COMMAND "${PROGRAM}" names OUTPUT_VARIABLE names COMMAND_ERROR_IS_FATAL ANY)
string(REGEX MATCHALL "[^\r\n]+" names "${names}")
if(names STREQUAL "")
    message(SEND_ERROR "${PROGRAM} names nothing")
endif()
foreach(name IN LISTS names)
    execute_process(COMMAND "${PROGRAM}" "${name}"
        RESULT_VARIABLE code OUTPUT_VARIABLE said ERROR_VARIABLE said)
    if(NOT code EQUAL 1 OR NOT said MATCHES "FAIL .${name}. a test must not"
            OR said MATCHES "the person's registry")
        message(SEND_ERROR "${name}: exit ${code}\n${said}")
    endif()
endforeach()
list(LENGTH names count)
message(STATUS "${count} acts, each refused by name")
